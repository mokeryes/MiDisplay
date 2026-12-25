#pragma once

// MiDisplay — 脱敏兼容性诊断报告构建器（纯 C++20 头文件，零 Win32 依赖）
// 对齐 macOS `DiagnosticReportBuilder.swift`：
// - 结构化模型 + Markdown 文本生成
// - 强制隐私脱敏红线：自动剥离/掩码 IPv4、IPv6、主机名、用户名、显示器序列号、本地路径与含个人名称的蓝牙/耳机设备名

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace DiagnosticReport
{
    inline constexpr char const* kRedactedIpToken = "[REDACTED_IP]";
    inline constexpr char const* kRedactedHostToken = "[REDACTED_HOST]";
    inline constexpr char const* kRedactedUserToken = "[REDACTED_USER]";
    inline constexpr char const* kRedactedSerialToken = "[REDACTED_SERIAL]";
    inline constexpr char const* kRedactedPathToken = "[REDACTED_PATH]";
    inline constexpr char const* kRedactedDeviceToken = "[REDACTED_DEVICE]";

    enum class ControlTier : int
    {
        Tier0 = 0, // Built-in / Native OS
        Tier1 = 1, // Smart Monitor (BLE/ADB)
        Tier2 = 2, // DDC/CI Hardware
        Tier3 = 3, // Software Dimming
        Tier4 = 4, // Unmanaged / Fallback
    };

    inline std::string_view ControlTierLabel(ControlTier tier) noexcept
    {
        switch (tier)
        {
        case ControlTier::Tier0: return "Tier 0 (Built-in / Native OS)";
        case ControlTier::Tier1: return "Tier 1 (Smart Monitor BLE/ADB)";
        case ControlTier::Tier2: return "Tier 2 (DDC/CI Hardware)";
        case ControlTier::Tier3: return "Tier 3 (Software Dimming)";
        case ControlTier::Tier4: return "Tier 4 (Unmanaged / Fallback)";
        }
        return "Tier 4 (Unmanaged / Fallback)";
    }

    enum class HdrState : int
    {
        Sdr = 0,
        HdrActive = 1,
        EdrActive = 2,
        Unsupported = 3,
        Unknown = 4,
    };

    inline std::string_view HdrStateLabel(HdrState state) noexcept
    {
        switch (state)
        {
        case HdrState::Sdr: return "SDR";
        case HdrState::HdrActive: return "HDR Active";
        case HdrState::EdrActive: return "EDR Active";
        case HdrState::Unsupported: return "Unsupported";
        case HdrState::Unknown: return "Unknown";
        }
        return "Unknown";
    }

    enum class AudioOutputCategory : int
    {
        HdmiDp = 0,
        Bluetooth = 1,
        BuiltIn = 2,
        Usb = 3,
        LineOut = 4,
        Virtual = 5,
        Unknown = 6,
    };

    inline std::string_view AudioOutputCategoryLabel(AudioOutputCategory category) noexcept
    {
        switch (category)
        {
        case AudioOutputCategory::HdmiDp: return "HDMI/DP";
        case AudioOutputCategory::Bluetooth: return "Bluetooth";
        case AudioOutputCategory::BuiltIn: return "BuiltIn";
        case AudioOutputCategory::Usb: return "USB";
        case AudioOutputCategory::LineOut: return "LineOut";
        case AudioOutputCategory::Virtual: return "Virtual";
        case AudioOutputCategory::Unknown: return "Unknown";
        }
        return "Unknown";
    }

    namespace Detail
    {
        inline char AsciiLower(char c) noexcept
        {
            unsigned char const uc = static_cast<unsigned char>(c);
            return (uc >= 'A' && uc <= 'Z') ? static_cast<char>(uc + ('a' - 'A')) : c;
        }

        inline char AsciiUpper(char c) noexcept
        {
            unsigned char const uc = static_cast<unsigned char>(c);
            return (uc >= 'a' && uc <= 'z') ? static_cast<char>(uc - ('a' - 'A')) : c;
        }

        inline bool IsAsciiAlpha(char c) noexcept
        {
            unsigned char const uc = static_cast<unsigned char>(c);
            return (uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z');
        }

        inline bool IsAsciiDigit(char c) noexcept
        {
            return c >= '0' && c <= '9';
        }

        inline bool IsAsciiHex(char c) noexcept
        {
            return IsAsciiDigit(c) || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
        }

        inline bool IsAsciiAlnum(char c) noexcept
        {
            return IsAsciiAlpha(c) || IsAsciiDigit(c);
        }

        inline bool IsWhitespace(char c) noexcept
        {
            return c == ' ' || c == '\t' || c == '\r' || c == '\n';
        }

        inline std::string ToLowerAscii(std::string_view sv)
        {
            std::string out;
            out.reserve(sv.size());
            for (char c : sv) out.push_back(AsciiLower(c));
            return out;
        }

        inline std::string Trim(std::string_view sv)
        {
            size_t start = 0;
            while (start < sv.size() && IsWhitespace(sv[start])) ++start;
            size_t end = sv.size();
            while (end > start && IsWhitespace(sv[end - 1])) --end;
            return std::string(sv.substr(start, end - start));
        }

        inline bool IsPathStartBoundary(std::string_view text, size_t pos) noexcept
        {
            if (pos == 0) return true;
            char const prev = text[pos - 1];
            return IsWhitespace(prev) || prev == '(' || prev == '[' || prev == '"' || prev == '\''
                || prev == '=' || prev == ',' || prev == ';' || prev == ':';
        }

        inline bool IsPathTerminator(char c) noexcept
        {
            return IsWhitespace(c) || c == '"' || c == '\'' || c == '`' || c == '<' || c == '>'
                || c == '|' || c == ')' || c == ']' || c == ',' || c == ';';
        }

        inline std::string ReplaceCaseInsensitiveLiteral(
            std::string const& input,
            std::string_view target,
            std::string_view replacement,
            size_t minLength)
        {
            std::string trimmed = Trim(target);
            if (trimmed.size() < minLength || input.empty())
            {
                return input;
            }
            std::string const lowerInput = ToLowerAscii(input);
            std::string const lowerTarget = ToLowerAscii(trimmed);

            std::string out;
            out.reserve(input.size());
            size_t pos = 0;
            while (pos < input.size())
            {
                size_t const found = lowerInput.find(lowerTarget, pos);
                if (found == std::string::npos)
                {
                    out.append(input, pos, input.size() - pos);
                    break;
                }
                out.append(input, pos, found - pos);
                out.append(replacement);
                pos = found + lowerTarget.size();
            }
            return out;
        }

        inline std::string RedactFilePaths(std::string const& input)
        {
            static constexpr std::array<std::string_view, 12> kUnixRoots = {
                "/Users/", "/home/", "/private/", "/var/", "/Volumes/", "/Library/",
                "/Applications/", "/tmp/", "/opt/", "/etc/", "/mnt/", "/root/"
            };

            std::string out;
            out.reserve(input.size());
            size_t i = 0;
            while (i < input.size())
            {
                bool matched = false;
                if (IsPathStartBoundary(input, i))
                {
                    // Windows drive path: C:\... or C:/...
                    if (i + 3 < input.size()
                        && IsAsciiAlpha(input[i])
                        && input[i + 1] == ':'
                        && (input[i + 2] == '\\' || input[i + 2] == '/')
                        && !IsPathTerminator(input[i + 3]))
                    {
                        matched = true;
                    }
                    // UNC path: \\server\share... (放行 Win32 GDI 设备命名空间 \\.\DISPLAY...)
                    else if (i + 3 < input.size()
                        && input[i] == '\\' && input[i + 1] == '\\'
                        && input[i + 2] != '.'
                        && (IsAsciiAlnum(input[i + 2]) || input[i + 2] == '_' || input[i + 2] == '-'))
                    {
                        size_t k = i + 2;
                        while (k < input.size() && (IsAsciiAlnum(input[k]) || input[k] == '.' || input[k] == '_' || input[k] == '-')) ++k;
                        if (k + 1 < input.size() && input[k] == '\\' && !IsPathTerminator(input[k + 1]))
                        {
                            matched = true;
                        }
                    }
                    // Home tilde path: ~/...
                    else if (i + 2 < input.size()
                        && input[i] == '~' && input[i + 1] == '/'
                        && !IsPathTerminator(input[i + 2]))
                    {
                        matched = true;
                    }
                    // Known Unix rooted paths (avoids false positives on HDMI/DP, DDC/CI, HDR/EDR)
                    else if (input[i] == '/')
                    {
                        std::string_view const rem(input.data() + i, input.size() - i);
                        for (auto root : kUnixRoots)
                        {
                            if (rem.size() >= root.size() && rem.substr(0, root.size()) == root)
                            {
                                matched = true;
                                break;
                            }
                        }
                    }
                }

                if (matched)
                {
                    out.append(kRedactedPathToken);
                    while (i < input.size() && !IsPathTerminator(input[i]))
                    {
                        ++i;
                    }
                }
                else
                {
                    out.push_back(input[i]);
                    ++i;
                }
            }
            return out;
        }

        inline bool IsValidIpv6Core(std::string_view core) noexcept
        {
            if (core.size() < 2) return false;
            size_t doubleColonCount = 0;
            size_t colonCount = 0;
            size_t groupCount = 0;

            size_t i = 0;
            while (i < core.size())
            {
                if (core[i] == ':')
                {
                    if (i + 1 < core.size() && core[i + 1] == ':')
                    {
                        ++doubleColonCount;
                        if (doubleColonCount > 1) return false;
                        colonCount += 2;
                        i += 2;
                        continue;
                    }
                    ++colonCount;
                    ++i;
                    continue;
                }
                size_t start = i;
                while (i < core.size() && IsAsciiHex(core[i])) ++i;
                size_t const len = i - start;
                if (len == 0 || len > 4) return false; // 8-hex EDID serial segment is rejected here
                ++groupCount;
                if (i < core.size() && core[i] != ':') return false;
            }
            if (colonCount < 2) return false;
            if (doubleColonCount == 0 && groupCount != 8) return false;
            if (doubleColonCount == 1 && groupCount > 7) return false;
            return true;
        }

        inline std::string RedactIpv6Addresses(std::string const& input)
        {
            std::string out;
            out.reserve(input.size());
            size_t i = 0;
            while (i < input.size())
            {
                // Bracketed IPv6: [fe80::1%en0]:19527
                if (input[i] == '[')
                {
                    size_t const closeBracket = input.find(']', i + 1);
                    if (closeBracket != std::string::npos)
                    {
                        std::string_view inside(input.data() + i + 1, closeBracket - (i + 1));
                        size_t const pct = inside.find('%');
                        std::string_view core = (pct == std::string_view::npos) ? inside : inside.substr(0, pct);
                        if (IsValidIpv6Core(core))
                        {
                            out.append(kRedactedIpToken);
                            i = closeBracket + 1;
                            if (i < input.size() && input[i] == ':')
                            {
                                size_t p = i + 1;
                                size_t digits = 0;
                                while (p < input.size() && IsAsciiDigit(input[p]) && digits < 5)
                                {
                                    ++p;
                                    ++digits;
                                }
                                if (digits > 0 && (p == input.size() || !IsAsciiDigit(input[p])))
                                {
                                    i = p;
                                }
                            }
                            continue;
                        }
                    }
                }

                // Unbracketed IPv6 token (including IPv4-mapped IPv6 like ::ffff:192.168.1.5)
                bool const prevOk = (i == 0) || (!IsAsciiAlnum(input[i - 1]) && input[i - 1] != ':');
                if (prevOk && (IsAsciiHex(input[i]) || input[i] == ':'))
                {
                    size_t j = i;
                    while (j < input.size() && (IsAsciiHex(input[j]) || input[j] == ':')) ++j;
                    // Check for IPv4-mapped IPv6 suffix (e.g. ::ffff:192.168.1.5)
                    size_t ipv4End = j;
                    bool isIpv4Mapped = false;
                    if (j > i && j < input.size() && input[j] == '.')
                    {
                        // Backtrack to the last ':' before the first IPv4 octet
                        size_t lastColon = j;
                        while (lastColon > i && input[lastColon - 1] != ':') --lastColon;
                        if (lastColon > i && input[lastColon - 1] == ':')
                        {
                            size_t p = lastColon;
                            bool v4ok = true;
                            for (int oct = 0; oct < 4; ++oct)
                            {
                                if (oct > 0)
                                {
                                    if (p >= input.size() || input[p] != '.') { v4ok = false; break; }
                                    ++p;
                                }
                                size_t dStart = p;
                                int val = 0;
                                while (p < input.size() && IsAsciiDigit(input[p]))
                                {
                                    val = val * 10 + (input[p] - '0');
                                    ++p;
                                    if (p - dStart > 3) { v4ok = false; break; }
                                }
                                if (!v4ok || p == dStart || val > 255) { v4ok = false; break; }
                            }
                            if (v4ok)
                            {
                                std::string_view prefix(input.data() + i, lastColon - i);
                                size_t colonCount = 0;
                                for (char c : prefix) if (c == ':') ++colonCount;
                                if (colonCount >= 2)
                                {
                                    isIpv4Mapped = true;
                                    ipv4End = p;
                                }
                            }
                        }
                    }
                    std::string_view core(input.data() + i, (isIpv4Mapped ? ipv4End : j) - i);
                    // Optional %scope
                    size_t k = isIpv4Mapped ? ipv4End : j;
                    if (k < input.size() && input[k] == '%')
                    {
                        size_t s = k + 1;
                        while (s < input.size() && (IsAsciiAlnum(input[s]) || input[s] == '_' || input[s] == '.' || input[s] == '-')) ++s;
                        if (s > k + 1) k = s;
                    }
                    bool const nextOk = (k == input.size())
                        || (!IsAsciiAlnum(input[k]) && input[k] != ':'
                            && !(isIpv4Mapped && input[k] == '.' && k + 1 < input.size() && IsAsciiDigit(input[k + 1])));
                    if (nextOk && (isIpv4Mapped || IsValidIpv6Core(core)))
                    {
                        out.append(kRedactedIpToken);
                        i = k;
                        continue;
                    }
                }

                out.push_back(input[i]);
                ++i;
            }
            return out;
        }

        inline std::string RedactIpv4Addresses(std::string const& input)
        {
            std::string out;
            out.reserve(input.size());
            size_t i = 0;
            while (i < input.size())
            {
                bool const prevOk = (i == 0) || (!IsAsciiAlnum(input[i - 1]) && input[i - 1] != '.');
                if (prevOk && IsAsciiDigit(input[i]))
                {
                    size_t pos = i;
                    bool ok = true;
                    for (int oct = 0; oct < 4; ++oct)
                    {
                        if (oct > 0)
                        {
                            if (pos >= input.size() || input[pos] != '.')
                            {
                                ok = false;
                                break;
                            }
                            ++pos;
                        }
                        size_t dStart = pos;
                        int value = 0;
                        while (pos < input.size() && IsAsciiDigit(input[pos]))
                        {
                            value = value * 10 + (input[pos] - '0');
                            ++pos;
                            if (pos - dStart > 3)
                            {
                                ok = false;
                                break;
                            }
                        }
                        if (!ok || pos == dStart || value > 255)
                        {
                            ok = false;
                            break;
                        }
                    }

                    if (ok)
                    {
                        // Optional :port
                        size_t endPos = pos;
                        if (endPos < input.size() && input[endPos] == ':')
                        {
                            size_t p = endPos + 1;
                            size_t digits = 0;
                            while (p < input.size() && IsAsciiDigit(input[p]) && digits < 5)
                            {
                                ++p;
                                ++digits;
                            }
                            if (digits > 0 && (p == input.size() || !IsAsciiDigit(input[p])))
                            {
                                endPos = p;
                            }
                        }
                        bool const nextOk = (endPos == input.size())
                            || (!IsAsciiAlnum(input[endPos])
                                && !(input[endPos] == '.' && endPos + 1 < input.size() && IsAsciiDigit(input[endPos + 1])));
                        if (nextOk)
                        {
                            out.append(kRedactedIpToken);
                            i = endPos;
                            continue;
                        }
                    }
                }
                out.push_back(input[i]);
                ++i;
            }
            return out;
        }

        inline std::string RedactSerialPatterns(std::string const& input)
        {
            // Pass 1: EDID key VVVV:PPPP:SSSSSSSS -> VVVV:PPPP:[REDACTED_SERIAL]
            std::string step1;
            step1.reserve(input.size());
            size_t i = 0;
            while (i < input.size())
            {
                bool const prevOk = (i == 0) || !IsAsciiAlnum(input[i - 1]);
                if (prevOk && i + 16 <= input.size()
                    && input[i + 4] == ':' && input[i + 9] == ':')
                {
                    bool hexOk = true;
                    for (size_t k = 0; k < 4; ++k)
                    {
                        if (!IsAsciiHex(input[i + k]) || !IsAsciiHex(input[i + 5 + k]))
                        {
                            hexOk = false;
                            break;
                        }
                    }
                    if (hexOk)
                    {
                        size_t s = i + 10;
                        while (s < input.size() && IsAsciiHex(input[s])) ++s;
                        size_t const serLen = s - (i + 10);
                        bool const nextOk = (s == input.size()) || !IsAsciiAlnum(input[s]);
                        if (serLen >= 6 && serLen <= 12 && nextOk)
                        {
                            step1.append(input, i, 10);
                            step1.append(kRedactedSerialToken);
                            i = s;
                            continue;
                        }
                    }
                }
                step1.push_back(input[i]);
                ++i;
            }

            // Pass 2: explicit serial key/value (edidSerialNumber / serialNumber / serial number / serial / s/n / sn)
            static constexpr std::array<std::string_view, 11> kSerialKeys = {
                "edidserialnumber", "serialnumber", "serial number", "serial_number", "serial-number",
                "serial no", "serial_no", "serial-no", "serial", "s/n", "sn"
            };
            std::string const lower = ToLowerAscii(step1);
            std::string out;
            out.reserve(step1.size());
            i = 0;
            while (i < step1.size())
            {
                bool const prevOk = (i == 0) || !IsAsciiAlnum(step1[i - 1]);
                bool matched = false;
                if (prevOk)
                {
                    for (auto key : kSerialKeys)
                    {
                        if (i + key.size() <= lower.size()
                            && std::string_view(lower.data() + i, key.size()) == key)
                        {
                            size_t p = i + key.size();
                            // Allow optional "." after "no" or whitespace + delimiter (: = #)
                            if (p < step1.size() && step1[p] == '.') ++p;
                            size_t wsStart = p;
                            while (p < step1.size() && (step1[p] == ' ' || step1[p] == '\t')) ++p;
                            bool hasDelim = false;
                            if (p < step1.size() && (step1[p] == ':' || step1[p] == '=' || step1[p] == '#'))
                            {
                                hasDelim = true;
                                ++p;
                                while (p < step1.size() && (step1[p] == ' ' || step1[p] == '\t')) ++p;
                            }
                            else if (p == wsStart)
                            {
                                continue; // key must be followed by delimiter or whitespace
                            }
                            if (!hasDelim && key == "sn") continue; // avoid matching plain word "sn ..."

                            size_t valStart = p;
                            while (p < step1.size() && (IsAsciiAlnum(step1[p]) || step1[p] == '.' || step1[p] == '_' || step1[p] == '-'))
                            {
                                ++p;
                            }
                            size_t const valLen = p - valStart;
                            if (valLen >= 4 && valLen <= 32 && IsAsciiAlnum(step1[valStart]))
                            {
                                out.append("serial=");
                                out.append(kRedactedSerialToken);
                                i = p;
                                matched = true;
                                break;
                            }
                        }
                    }
                }
                if (!matched)
                {
                    out.push_back(step1[i]);
                    ++i;
                }
            }
            return out;
        }

        inline std::string RedactPersonalAudioDeviceNames(std::string const& input)
        {
            static constexpr std::array<std::string_view, 12> kAudioKeywords = {
                "airpods", "headphones", "headphone", "earbuds", "earbud",
                "headset", "freebuds", "beats", "speakers", "speaker", "buds", "macbook"
            };
            static constexpr std::array<std::string_view, 3> kPossessives = {
                "'s", "\xE2\x80\x99s", "\xE7\x9A\x84" // 's, ’s, 的
            };

            std::string result = input;
            bool changed = true;
            int guard = 0;
            while (changed && guard < 32)
            {
                changed = false;
                ++guard;
                std::string const lower = ToLowerAscii(result);
                for (auto poss : kPossessives)
                {
                    size_t searchPos = 0;
                    while (searchPos < result.size())
                    {
                        size_t const pPos = lower.find(poss, searchPos);
                        if (pPos == std::string::npos) break;

                        size_t afterPoss = pPos + poss.size();
                        while (afterPoss < result.size() && result[afterPoss] == ' ') ++afterPoss;

                        // Check if followed by an audio device keyword
                        size_t kwEnd = std::string::npos;
                        for (auto kw : kAudioKeywords)
                        {
                            if (afterPoss + kw.size() <= lower.size()
                                && std::string_view(lower.data() + afterPoss, kw.size()) == kw)
                            {
                                size_t end = afterPoss + kw.size();
                                // Consume optional trailing model qualifier (" Pro", " Max", " 2")
                                size_t q = end;
                                if (q < result.size() && result[q] == ' ')
                                {
                                    size_t wStart = q + 1;
                                    size_t wEnd = wStart;
                                    while (wEnd < result.size() && IsAsciiAlnum(result[wEnd])) ++wEnd;
                                    std::string_view suffix(lower.data() + wStart, wEnd - wStart);
                                    if (suffix == "pro" || suffix == "max" || suffix == "mini"
                                        || (!suffix.empty() && IsAsciiDigit(suffix[0])))
                                    {
                                        end = wEnd;
                                    }
                                }
                                kwEnd = end;
                                break;
                            }
                        }

                        if (kwEnd != std::string::npos && pPos > 0)
                        {
                            // Walk backwards to capture owner's name token before possessive
                            size_t ownerStart = pPos;
                            while (ownerStart > 0 && result[ownerStart - 1] == ' ') --ownerStart;
                            while (ownerStart > 0)
                            {
                                char const c = result[ownerStart - 1];
                                if (IsWhitespace(c) || c == '=' || c == ':' || c == '"' || c == '\''
                                    || c == '(' || c == '[' || c == ',' || c == ';')
                                {
                                    break;
                                }
                                --ownerStart;
                            }
                            if (ownerStart < pPos)
                            {
                                result.replace(ownerStart, kwEnd - ownerStart, kRedactedDeviceToken);
                                changed = true;
                                break;
                            }
                        }
                        searchPos = pPos + poss.size();
                    }
                    if (changed) break;
                }
            }
            return result;
        }
    } // namespace Detail

    // 归一化 3 字符 EDID PNP 厂商码（支持 "DEL" 或 "XMI27B3"，无效返回 "UNK"）
    inline std::string NormalizeEdidVendorCode(std::string_view raw)
    {
        std::string trimmed = Detail::Trim(raw);
        if (trimmed.size() < 3) return "UNK";
        std::string code;
        code.reserve(3);
        for (size_t i = 0; i < 3; ++i)
        {
            if (!Detail::IsAsciiAlpha(trimmed[i])) return "UNK";
            code.push_back(Detail::AsciiUpper(trimmed[i]));
        }
        return code;
    }

    // 将原始音频传输/设备名归类为脱敏分类，彻底丢弃原始设备名
    inline AudioOutputCategory ClassifyAudioOutput(
        std::string_view transportHint,
        std::string_view rawDeviceName = {})
    {
        std::string combined;
        combined.reserve(transportHint.size() + rawDeviceName.size() + 1);
        combined.append(transportHint);
        combined.push_back(' ');
        combined.append(rawDeviceName);
        std::string const lower = Detail::ToLowerAscii(combined);

        auto has = [&](std::string_view needle) {
            return lower.find(needle) != std::string::npos;
        };

        if (has("bluetooth") || has("airpods") || has("ble") || has("headset")
            || has("earbuds") || has("beats") || has("bt audio") || has("a2dp") || has("hfp"))
        {
            return AudioOutputCategory::Bluetooth;
        }
        if (has("hdmi") || has("displayport") || has("dp audio") || has("thunderbolt") || has("monitor audio"))
        {
            return AudioOutputCategory::HdmiDp;
        }
        if (has("built-in") || has("builtin") || has("internal")
            || (has("speakers") && !has("usb")))
        {
            return AudioOutputCategory::BuiltIn;
        }
        if (has("usb") || has("dac"))
        {
            return AudioOutputCategory::Usb;
        }
        if (has("line out") || has("3.5mm") || has("headphone") || has("aux"))
        {
            return AudioOutputCategory::LineOut;
        }
        if (has("virtual") || has("aggregate") || has("loopback"))
        {
            return AudioOutputCategory::Virtual;
        }
        return AudioOutputCategory::Unknown;
    }

    struct SanitizationContext
    {
        std::string hostName;
        std::string userName;
        std::string fullUserName;
        std::vector<std::string> knownSerialNumbers;
        std::vector<std::string> rawAudioDeviceNames;
    };

    // 对任意自由文本执行强制隐私脱敏（剥离路径、主机名、用户名、序列号、IPv4/IPv6、个人蓝牙设备名）
    inline std::string SanitizeDiagnosticText(
        std::string_view text,
        SanitizationContext const& ctx = {})
    {
        if (text.empty()) return {};
        std::string out(text);

        // 1. 先剥离本地文件路径，避免后续用户名替换把路径截断
        out = Detail::RedactFilePaths(out);

        // 2. 剥离上下文显式声明的敏感实体
        for (auto const& rawAudio : ctx.rawAudioDeviceNames)
        {
            out = Detail::ReplaceCaseInsensitiveLiteral(out, rawAudio, kRedactedDeviceToken, 2);
        }
        for (auto const& serial : ctx.knownSerialNumbers)
        {
            out = Detail::ReplaceCaseInsensitiveLiteral(out, serial, kRedactedSerialToken, 3);
        }
        if (!ctx.hostName.empty())
        {
            std::string const trimmedHost = Detail::Trim(ctx.hostName);
            out = Detail::ReplaceCaseInsensitiveLiteral(out, trimmedHost, kRedactedHostToken, 2);
            std::string const lowerHost = Detail::ToLowerAscii(trimmedHost);
            if (lowerHost.size() > 6 && lowerHost.substr(lowerHost.size() - 6) == ".local")
            {
                out = Detail::ReplaceCaseInsensitiveLiteral(
                    out,
                    trimmedHost.substr(0, trimmedHost.size() - 6),
                    kRedactedHostToken,
                    2);
            }
        }
        if (!ctx.fullUserName.empty())
        {
            out = Detail::ReplaceCaseInsensitiveLiteral(out, ctx.fullUserName, kRedactedUserToken, 2);
        }
        if (!ctx.userName.empty())
        {
            out = Detail::ReplaceCaseInsensitiveLiteral(out, ctx.userName, kRedactedUserToken, 2);
        }

        // 3. 剥离 IPv6（含方括号端口与 %iface）
        out = Detail::RedactIpv6Addresses(out);

        // 4. 剥离 IPv4（严格校验每段 0..255，不误伤 Windows 版本号如 10.0.26100.1742）
        out = Detail::RedactIpv4Addresses(out);

        // 5. 剥离序列号模式
        out = Detail::RedactSerialPatterns(out);

        // 6. 剥离含个人名称的蓝牙/耳机设备名
        out = Detail::RedactPersonalAudioDeviceNames(out);

        return out;
    }

    struct DisplayReportEntry
    {
        std::string edidVendorCode;
        std::string modelName;
        int resolutionWidth{ 0 };
        int resolutionHeight{ 0 };
        double physicalWidthMm{ 0.0 };
        double physicalHeightMm{ 0.0 };
        ControlTier controlTier{ ControlTier::Tier4 };
        std::vector<uint8_t> supportedVcpCodes;
        HdrState hdrState{ HdrState::Unknown };
        std::string capabilitiesNote;

        std::string FormattedVcpList() const
        {
            if (supportedVcpCodes.empty()) return "None";
            std::set<uint8_t> sorted(supportedVcpCodes.begin(), supportedVcpCodes.end());
            std::string out;
            bool first = true;
            for (uint8_t code : sorted)
            {
                if (!first) out.append(", ");
                first = false;
                char buf[8]{};
                std::snprintf(buf, sizeof(buf), "0x%02X", static_cast<unsigned>(code));
                out.append(buf);
            }
            return out;
        }
    };

    struct AudioTopoEndpointReportEntry
    {
        std::string hostTag;      // "local" | "peer"
        std::string uid;          // WASAPI platformUid
        std::string name;         // 端点名称
        std::string epCid;        // 规范化 ContainerID 或 "-"
        std::string epTr;         // "hdmi" | "dp" | "usbc" | "-"
        std::string jackConn;     // KSJACK_SINK_INFORMATION ConnType: "hdmi" | "dp" | "none"
        std::string portId;       // KSJACK_SINK_INFORMATION PortId: "0:0x..." | "-"
        std::string edidIds;      // "XMI27B3(0xa961:0x27b3)" | "-"
        std::string sinkDesc;     // ELD SinkDescription 或 "-"
        std::string boundKey;     // 绑定的 physicalDisplayKey 或 "<unbound>"
        bool visible{ true };     // ResolvePhysicalTopologyAudioVisibility 结果
        std::string projName;     // 物理拓扑投影展示名
    };

    struct AudioTopoTargetReportEntry
    {
        std::string displayKey;         // \\?\DISPLAY#XMI27B3#...
        std::string name;               // 友好名称
        bool active{ true };            // !target.isInactive
        std::string targetCid;          // 规范化 ContainerID 或 "-"
        std::string targetTr;           // "hdmi" | "dp" | "usbc" | "-"
        std::string adapterLuid;        // CCD adapterId: "0:0x..." | "-"
        std::string vidpnTargetId;      // 如 "4354" | "-"
        uint32_t connectorInstance{ 0 };
        std::string edidIds;            // "XMI27B3(0xa961:0x27b3)" | "-"
    };

    struct ReportInput
    {
        std::string appVersion;
        std::string osPlatform{ "Windows" };
        std::string osVersion;
        std::vector<DisplayReportEntry> displays;
        AudioOutputCategory defaultAudioOutputCategory{ AudioOutputCategory::Unknown };
        std::string audioRoutingPolicy;
        bool localSeamWarpEnabled{ false };
        std::optional<bool> localSeamWarpRecommended;
        bool includeAudioTopoSection{ false };
        std::vector<AudioTopoEndpointReportEntry> audioTopoEndpoints;
        std::vector<AudioTopoTargetReportEntry> audioTopoTargets;
    };

    struct SanitizedReport
    {
        std::string appVersion;
        std::string osSummary;
        std::vector<DisplayReportEntry> displays;
        AudioOutputCategory defaultAudioOutputCategory{ AudioOutputCategory::Unknown };
        std::string audioRoutingPolicy;
        bool localSeamWarpEnabled{ false };
        std::optional<bool> localSeamWarpRecommended;
        std::string markdown;
    };

    namespace Detail
    {
        inline std::string SanitizeSingleLineField(
            std::string_view raw,
            std::string_view fallback,
            SanitizationContext const& ctx)
        {
            std::string cleaned = SanitizeDiagnosticText(raw, ctx);
            for (char& c : cleaned)
            {
                if (c == '\r' || c == '\n') c = ' ';
            }
            cleaned = Trim(cleaned);
            return cleaned.empty() ? std::string(fallback) : cleaned;
        }

        inline std::string EscapeMarkdownCell(std::string text)
        {
            for (char& c : text)
            {
                if (c == '|') c = '/';
            }
            return text;
        }
    } // namespace Detail

    inline SanitizedReport BuildSanitizedReport(
        ReportInput const& input,
        SanitizationContext const& ctx = {})
    {
        SanitizedReport report{};
        report.appVersion = Detail::SanitizeSingleLineField(input.appVersion, "Unknown", ctx);
        std::string const safePlatform = Detail::SanitizeSingleLineField(input.osPlatform, "Unknown", ctx);
        std::string const safeOsVer = Detail::SanitizeSingleLineField(input.osVersion, "Unknown", ctx);
        if (Detail::ToLowerAscii(safeOsVer).starts_with(Detail::ToLowerAscii(safePlatform)))
        {
            report.osSummary = safeOsVer;
        }
        else
        {
            report.osSummary = safePlatform + " " + safeOsVer;
        }
        report.defaultAudioOutputCategory = input.defaultAudioOutputCategory;
        report.audioRoutingPolicy = Detail::SanitizeSingleLineField(input.audioRoutingPolicy, "Default", ctx);
        report.localSeamWarpEnabled = input.localSeamWarpEnabled;
        report.localSeamWarpRecommended = input.localSeamWarpRecommended;

        report.displays.reserve(input.displays.size());
        for (auto const& d : input.displays)
        {
            DisplayReportEntry sanitized{};
            sanitized.edidVendorCode = NormalizeEdidVendorCode(d.edidVendorCode);
            sanitized.modelName = Detail::SanitizeSingleLineField(d.modelName, "Unknown Display", ctx);
            sanitized.resolutionWidth = std::max(0, d.resolutionWidth);
            sanitized.resolutionHeight = std::max(0, d.resolutionHeight);
            sanitized.physicalWidthMm = (std::isfinite(d.physicalWidthMm) && d.physicalWidthMm > 0.0) ? d.physicalWidthMm : 0.0;
            sanitized.physicalHeightMm = (std::isfinite(d.physicalHeightMm) && d.physicalHeightMm > 0.0) ? d.physicalHeightMm : 0.0;
            sanitized.controlTier = d.controlTier;
            {
                std::set<uint8_t> uniq(d.supportedVcpCodes.begin(), d.supportedVcpCodes.end());
                sanitized.supportedVcpCodes.assign(uniq.begin(), uniq.end());
            }
            sanitized.hdrState = d.hdrState;
            if (!d.capabilitiesNote.empty())
            {
                sanitized.capabilitiesNote = Detail::SanitizeSingleLineField(d.capabilitiesNote, "", ctx);
            }
            report.displays.push_back(std::move(sanitized));
        }

        std::ostringstream md;
        md << "### MiDisplay Sanitized Compatibility Report\n\n";
        md << "- **App Version**: `" << report.appVersion << "`\n";
        md << "- **OS**: `" << report.osSummary << "`\n";
        md << "- **Default Audio Output Category**: `" << AudioOutputCategoryLabel(report.defaultAudioOutputCategory) << "`\n";
        md << "- **Audio Routing Policy**: `" << report.audioRoutingPolicy << "`\n";
        if (report.localSeamWarpRecommended.has_value())
        {
            md << "- **Local Seam Warp**: `" << (report.localSeamWarpEnabled ? "Enabled" : "Disabled")
               << "` (Recommended: `" << (*report.localSeamWarpRecommended ? "Yes" : "No") << "`)\n";
        }
        else
        {
            md << "- **Local Seam Warp**: `" << (report.localSeamWarpEnabled ? "Enabled" : "Disabled") << "`\n";
        }
        md << "\n#### Displays (" << report.displays.size() << ")\n";
        if (report.displays.empty())
        {
            md << "- None detected\n";
        }
        else
        {
            md << "| # | EDID Vendor | Model | Resolution | Physical Size | Control Tier | MCCS Capabilities (VCP) | HDR/EDR |\n";
            md << "|---|---|---|---|---|---|---|---|\n";
            for (size_t idx = 0; idx < report.displays.size(); ++idx)
            {
                auto const& d = report.displays[idx];
                std::string const resStr = (d.resolutionWidth > 0 && d.resolutionHeight > 0)
                    ? (std::to_string(d.resolutionWidth) + "x" + std::to_string(d.resolutionHeight))
                    : "Unknown";
                std::string const sizeStr = (d.physicalWidthMm > 0.0 && d.physicalHeightMm > 0.0)
                    ? (std::to_string(static_cast<int>(std::llround(d.physicalWidthMm))) + "x"
                        + std::to_string(static_cast<int>(std::llround(d.physicalHeightMm))) + " mm")
                    : "Unknown";
                std::string vcpSummary = d.FormattedVcpList();
                if (!d.capabilitiesNote.empty())
                {
                    vcpSummary += " (" + d.capabilitiesNote + ")";
                }
                md << "| " << (idx + 1)
                   << " | `" << d.edidVendorCode << "`"
                   << " | " << Detail::EscapeMarkdownCell(d.modelName)
                   << " | " << resStr
                   << " | " << sizeStr
                   << " | " << ControlTierLabel(d.controlTier)
                   << " | `" << Detail::EscapeMarkdownCell(vcpSummary) << "`"
                   << " | " << HdrStateLabel(d.hdrState) << " |\n";
            }
        }

        if (input.includeAudioTopoSection
            || !input.audioTopoEndpoints.empty()
            || !input.audioTopoTargets.empty())
        {
            auto sanitizeCell = [&](std::string_view raw, std::string_view fallback) -> std::string {
                return Detail::EscapeMarkdownCell(Detail::SanitizeSingleLineField(raw, fallback, ctx));
            };

            md << "\n#### Audio Topology Binding ([AudioTopoBind])\n";
            md << "\n##### WASAPI Display Endpoints (" << input.audioTopoEndpoints.size() << ")\n";
            if (input.audioTopoEndpoints.empty())
            {
                md << "- None detected\n";
            }
            else
            {
                md << "| Host | UID | Name | epCid | epTr | jackConn | portId | edidIds | sinkDesc | boundKey | visible | projName |\n";
                md << "|---|---|---|---|---|---|---|---|---|---|---|---|\n";
                for (auto const& ep : input.audioTopoEndpoints)
                {
                    md << "| " << sanitizeCell(ep.hostTag, "local")
                       << " | `" << sanitizeCell(ep.uid, "-") << "`"
                       << " | " << sanitizeCell(ep.name, "-")
                       << " | `" << sanitizeCell(ep.epCid, "-") << "`"
                       << " | `" << sanitizeCell(ep.epTr, "-") << "`"
                       << " | `" << sanitizeCell(ep.jackConn, "none") << "`"
                       << " | `" << sanitizeCell(ep.portId, "-") << "`"
                       << " | `" << sanitizeCell(ep.edidIds, "-") << "`"
                       << " | " << sanitizeCell(ep.sinkDesc, "-")
                       << " | `" << sanitizeCell(ep.boundKey, "<unbound>") << "`"
                       << " | " << (ep.visible ? "true" : "false")
                       << " | " << sanitizeCell(ep.projName, "-") << " |\n";
                }
            }

            md << "\n##### Physical Display Targets (" << input.audioTopoTargets.size() << ")\n";
            if (input.audioTopoTargets.empty())
            {
                md << "- None detected\n";
            }
            else
            {
                md << "| displayKey | Name | active | targetCid | targetTr | adapterLuid | vidpnTargetId | connectorInstance | edidIds |\n";
                md << "|---|---|---|---|---|---|---|---|---|\n";
                for (auto const& tgt : input.audioTopoTargets)
                {
                    md << "| `" << sanitizeCell(tgt.displayKey, "-") << "`"
                       << " | " << sanitizeCell(tgt.name, "-")
                       << " | " << (tgt.active ? "true" : "false")
                       << " | `" << sanitizeCell(tgt.targetCid, "-") << "`"
                       << " | `" << sanitizeCell(tgt.targetTr, "-") << "`"
                       << " | `" << sanitizeCell(tgt.adapterLuid, "-") << "`"
                       << " | `" << sanitizeCell(tgt.vidpnTargetId, "-") << "`"
                       << " | " << tgt.connectorInstance
                       << " | `" << sanitizeCell(tgt.edidIds, "-") << "` |\n";
                }
            }
        }

        // 终局二次全量消毒兜底（纵深防御）
        report.markdown = SanitizeDiagnosticText(md.str(), ctx);
        return report;
    }
} // namespace DiagnosticReport
