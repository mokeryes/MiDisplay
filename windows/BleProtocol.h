#pragma once

// 跨平台纯 C++20 BLE 协议、广播短 ID 提取、双通道择优路由与多显示器配置编解码。
// 零 Win32 / WinRT 头文件依赖，可在 macOS (clang++) 与 Windows (MSVC) 上直接独立编译和单元测试。

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace BleProtocol
{
    inline constexpr std::string_view kServiceUuid = "7E3A0001-9B4C-4F12-A8D5-6C1E2B3A4D00";
    inline constexpr std::string_view kCommandWriteUuid = "7E3A0002-9B4C-4F12-A8D5-6C1E2B3A4D00";
    inline constexpr std::string_view kStateNotifyUuid = "7E3A0003-9B4C-4F12-A8D5-6C1E2B3A4D00";
    inline constexpr std::string_view kCccdUuid = "00002902-0000-1000-8000-00805F9B34FB";

    inline constexpr std::string_view kDefaultBleToken = "MonitorSwitchBLE";
    inline constexpr std::string_view kDefaultMonitorName = "Redmi G Pro 27U";
    inline constexpr std::string_view kRateLimitedError = "rate_limited";
    inline constexpr std::string_view kUnauthorizedError = "unauthorized";
    inline constexpr std::string_view kInvalidArgumentError = "invalid_argument";

    inline constexpr size_t kMaxTokenBytes = 113;
    inline constexpr size_t kMaxCommandFrameBytes = 119; // < 120 bytes (matching BleControlService.java)
    inline constexpr size_t kMaxLineBytes = 512;

    inline constexpr int kInitialRetryBackoffMs = 1000;
    inline constexpr int kMaxRetryBackoffMs = 15000;
    inline constexpr int kRateLimitedBackoffMs = 30000;

    // BLE Advertising Data (AD) Section Types
    inline constexpr uint8_t kAdTypeIncompleteUuids128 = 0x06;
    inline constexpr uint8_t kAdTypeCompleteUuids128 = 0x07;
    inline constexpr uint8_t kAdTypeShortLocalName = 0x08;
    inline constexpr uint8_t kAdTypeCompleteLocalName = 0x09;
    inline constexpr uint8_t kAdTypeServiceData128 = 0x21;
    inline constexpr uint8_t kAdTypeManufacturerData = 0xFF;

    // 7E3A0001-9B4C-4F12-A8D5-6C1E2B3A4D00 在 BLE 广播帧中的 16 字节小端序表示
    inline constexpr std::array<uint8_t, 16> kServiceUuidWireLe = {
        0x00, 0x4D, 0x3A, 0x2B, 0x1E, 0x6C, 0xD5, 0xA8,
        0x12, 0x4F, 0x4C, 0x9B, 0x01, 0x00, 0x3A, 0x7E
    };

    inline constexpr std::array<int, 4> kValidSourceIds = { 29, 23, 24, 30 };

    // 端口归属主机操作系统（1:1 对齐 Android MiDisplayBLE.apk & macOS 线协议）
    enum class ConnectedHostOS : int
    {
        None = 0,
        Mac = 1,
        Win = 2,
    };

    inline std::optional<ConnectedHostOS> ParseHostOs(std::string_view raw) noexcept
    {
        auto lowerEq = [](std::string_view a, std::string_view b) noexcept {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i)
            {
                char ch = a[i];
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
                if (ch != b[i]) return false;
            }
            return true;
        };
        if (lowerEq(raw, "mac")) return ConnectedHostOS::Mac;
        if (lowerEq(raw, "win")) return ConnectedHostOS::Win;
        return std::nullopt;
    }

    inline std::string_view HostOsToString(ConnectedHostOS os) noexcept
    {
        switch (os)
        {
        case ConnectedHostOS::Mac: return "mac";
        case ConnectedHostOS::Win: return "win";
        case ConnectedHostOS::None: break;
        }
        return "";
    }

    inline bool IsValidHostId(std::string_view hostId) noexcept
    {
        if (hostId.size() < 4 || hostId.size() > 16) return false;
        for (char ch : hostId)
        {
            bool ok = (ch >= '0' && ch <= '9')
                || (ch >= 'A' && ch <= 'Z')
                || (ch >= 'a' && ch <= 'z')
                || ch == '-' || ch == '_';
            if (!ok) return false;
        }
        return true;
    }

    inline std::optional<std::string> NormalizeHostId(std::string_view hostId)
    {
        if (!IsValidHostId(hostId)) return std::nullopt;
        std::string out;
        out.reserve(hostId.size());
        for (char ch : hostId)
        {
            if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
            out.push_back(ch);
        }
        return out;
    }

    namespace Detail
    {
        inline bool IsAsciiSpace(char ch) noexcept
        {
            return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' || ch == '\v';
        }

        inline std::string_view TrimAscii(std::string_view text) noexcept
        {
            size_t begin = 0;
            size_t end = text.size();
            while (begin < end && IsAsciiSpace(text[begin])) ++begin;
            while (end > begin && IsAsciiSpace(text[end - 1])) --end;
            return text.substr(begin, end - begin);
        }

        inline int HexNibble(char ch) noexcept
        {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
            if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
            return -1;
        }

        inline char UpperHexChar(uint8_t nibble) noexcept
        {
            return static_cast<char>(nibble < 10 ? ('0' + nibble) : ('A' + (nibble - 10)));
        }

        inline char LowerHexChar(uint8_t nibble) noexcept
        {
            return static_cast<char>(nibble < 10 ? ('0' + nibble) : ('a' + (nibble - 10)));
        }

        inline std::optional<int> ParseDecimalInt(std::string_view text, int minVal, int maxVal) noexcept
        {
            if (text.empty() || text.size() > 9) return std::nullopt;
            size_t idx = 0;
            bool neg = false;
            if (text[0] == '-')
            {
                neg = true;
                idx = 1;
                if (idx >= text.size()) return std::nullopt;
            }
            long long acc = 0;
            for (; idx < text.size(); ++idx)
            {
                char ch = text[idx];
                if (ch < '0' || ch > '9') return std::nullopt;
                acc = acc * 10 + (ch - '0');
                if (acc > 100000000LL) return std::nullopt;
            }
            long long val = neg ? -acc : acc;
            if (val < minVal || val > maxVal) return std::nullopt;
            return static_cast<int>(val);
        }

        inline void AppendUtf8Codepoint(std::string& out, uint32_t cp)
        {
            if (cp <= 0x7F)
            {
                out.push_back(static_cast<char>(cp));
            }
            else if (cp <= 0x7FF)
            {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            else if (cp <= 0xFFFF)
            {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            else if (cp <= 0x10FFFF)
            {
                out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        }

        // 轻量严格 RFC 8259 JSON 解析器（仅依赖标准库）
        struct JsonValue
        {
            enum class Type { Null, Bool, Int, String, Array, Object };
            Type type{ Type::Null };
            bool boolVal{ false };
            int intVal{ 0 };
            std::string strVal;
            std::vector<JsonValue> arrayVal;
            std::vector<std::pair<std::string, JsonValue>> objectVal;

            JsonValue const* Find(std::string_view key) const noexcept
            {
                if (type != Type::Object) return nullptr;
                for (auto const& kv : objectVal)
                {
                    if (kv.first == key) return &kv.second;
                }
                return nullptr;
            }
        };

        class JsonReader
        {
        public:
            explicit JsonReader(std::string_view input) noexcept : m_in(input) {}

            std::optional<JsonValue> ParseDocument()
            {
                SkipWs();
                auto val = ParseValue(0);
                if (!val) return std::nullopt;
                SkipWs();
                if (m_pos != m_in.size()) return std::nullopt;
                return val;
            }

        private:
            void SkipWs() noexcept
            {
                while (m_pos < m_in.size())
                {
                    char c = m_in[m_pos];
                    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++m_pos;
                    else break;
                }
            }

            std::optional<uint16_t> ParseHex4() noexcept
            {
                if (m_pos + 4 > m_in.size()) return std::nullopt;
                uint16_t v = 0;
                for (int i = 0; i < 4; ++i)
                {
                    int nib = HexNibble(m_in[m_pos++]);
                    if (nib < 0) return std::nullopt;
                    v = static_cast<uint16_t>((v << 4) | nib);
                }
                return v;
            }

            std::optional<std::string> ParseString()
            {
                if (m_pos >= m_in.size() || m_in[m_pos] != '"') return std::nullopt;
                ++m_pos;
                std::string out;
                while (m_pos < m_in.size())
                {
                    unsigned char uc = static_cast<unsigned char>(m_in[m_pos++]);
                    if (uc == '"') return out;
                    if (uc < 0x20) return std::nullopt;
                    if (uc != '\\')
                    {
                        out.push_back(static_cast<char>(uc));
                        continue;
                    }
                    if (m_pos >= m_in.size()) return std::nullopt;
                    char esc = m_in[m_pos++];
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
                        auto first = ParseHex4();
                        if (!first) return std::nullopt;
                        uint32_t cp = *first;
                        if (cp >= 0xD800 && cp <= 0xDBFF)
                        {
                            if (m_pos + 2 > m_in.size() || m_in[m_pos] != '\\' || m_in[m_pos + 1] != 'u')
                                return std::nullopt;
                            m_pos += 2;
                            auto second = ParseHex4();
                            if (!second || *second < 0xDC00 || *second > 0xDFFF) return std::nullopt;
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (*second - 0xDC00));
                        }
                        else if (cp >= 0xDC00 && cp <= 0xDFFF)
                        {
                            return std::nullopt;
                        }
                        AppendUtf8Codepoint(out, cp);
                        break;
                    }
                    default:
                        return std::nullopt;
                    }
                }
                return std::nullopt;
            }

            std::optional<JsonValue> ParseNumber()
            {
                size_t start = m_pos;
                if (m_pos < m_in.size() && m_in[m_pos] == '-') ++m_pos;
                if (m_pos >= m_in.size() || m_in[m_pos] < '0' || m_in[m_pos] > '9') return std::nullopt;
                if (m_in[m_pos] == '0')
                {
                    ++m_pos;
                }
                else
                {
                    while (m_pos < m_in.size() && m_in[m_pos] >= '0' && m_in[m_pos] <= '9') ++m_pos;
                }
                bool isFloat = false;
                if (m_pos < m_in.size() && m_in[m_pos] == '.')
                {
                    isFloat = true;
                    ++m_pos;
                    if (m_pos >= m_in.size() || m_in[m_pos] < '0' || m_in[m_pos] > '9') return std::nullopt;
                    while (m_pos < m_in.size() && m_in[m_pos] >= '0' && m_in[m_pos] <= '9') ++m_pos;
                }
                if (m_pos < m_in.size() && (m_in[m_pos] == 'e' || m_in[m_pos] == 'E'))
                {
                    isFloat = true;
                    ++m_pos;
                    if (m_pos < m_in.size() && (m_in[m_pos] == '+' || m_in[m_pos] == '-')) ++m_pos;
                    if (m_pos >= m_in.size() || m_in[m_pos] < '0' || m_in[m_pos] > '9') return std::nullopt;
                    while (m_pos < m_in.size() && m_in[m_pos] >= '0' && m_in[m_pos] <= '9') ++m_pos;
                }
                JsonValue v;
                if (isFloat)
                {
                    v.type = JsonValue::Type::Null; // 浮点扩展字段安全跳过，不作为协议整型字段使用
                    return v;
                }
                auto parsed = ParseDecimalInt(m_in.substr(start, m_pos - start), -100000000, 100000000);
                if (!parsed)
                {
                    v.type = JsonValue::Type::Null;
                    return v;
                }
                v.type = JsonValue::Type::Int;
                v.intVal = *parsed;
                return v;
            }

            bool MatchLiteral(std::string_view lit) noexcept
            {
                if (m_in.substr(m_pos, lit.size()) == lit)
                {
                    m_pos += lit.size();
                    return true;
                }
                return false;
            }

            std::optional<JsonValue> ParseValue(int depth)
            {
                if (depth > 16) return std::nullopt;
                SkipWs();
                if (m_pos >= m_in.size()) return std::nullopt;
                char c = m_in[m_pos];
                if (c == '"')
                {
                    auto s = ParseString();
                    if (!s) return std::nullopt;
                    JsonValue v;
                    v.type = JsonValue::Type::String;
                    v.strVal = std::move(*s);
                    return v;
                }
                if (c == '{')
                {
                    ++m_pos;
                    JsonValue v;
                    v.type = JsonValue::Type::Object;
                    SkipWs();
                    if (m_pos < m_in.size() && m_in[m_pos] == '}')
                    {
                        ++m_pos;
                        return v;
                    }
                    for (;;)
                    {
                        SkipWs();
                        auto key = ParseString();
                        if (!key) return std::nullopt;
                        SkipWs();
                        if (m_pos >= m_in.size() || m_in[m_pos] != ':') return std::nullopt;
                        ++m_pos;
                        auto val = ParseValue(depth + 1);
                        if (!val) return std::nullopt;
                        bool replaced = false;
                        for (auto& existing : v.objectVal)
                        {
                            if (existing.first == *key)
                            {
                                existing.second = std::move(*val);
                                replaced = true;
                                break;
                            }
                        }
                        if (!replaced) v.objectVal.emplace_back(std::move(*key), std::move(*val));
                        SkipWs();
                        if (m_pos >= m_in.size()) return std::nullopt;
                        if (m_in[m_pos] == '}')
                        {
                            ++m_pos;
                            return v;
                        }
                        if (m_in[m_pos] != ',') return std::nullopt;
                        ++m_pos;
                    }
                }
                if (c == '[')
                {
                    ++m_pos;
                    JsonValue v;
                    v.type = JsonValue::Type::Array;
                    SkipWs();
                    if (m_pos < m_in.size() && m_in[m_pos] == ']')
                    {
                        ++m_pos;
                        return v;
                    }
                    for (;;)
                    {
                        auto elem = ParseValue(depth + 1);
                        if (!elem) return std::nullopt;
                        v.arrayVal.push_back(std::move(*elem));
                        SkipWs();
                        if (m_pos >= m_in.size()) return std::nullopt;
                        if (m_in[m_pos] == ']')
                        {
                            ++m_pos;
                            return v;
                        }
                        if (m_in[m_pos] != ',') return std::nullopt;
                        ++m_pos;
                    }
                }
                if (c == 't' && MatchLiteral("true"))
                {
                    JsonValue v;
                    v.type = JsonValue::Type::Bool;
                    v.boolVal = true;
                    return v;
                }
                if (c == 'f' && MatchLiteral("false"))
                {
                    JsonValue v;
                    v.type = JsonValue::Type::Bool;
                    v.boolVal = false;
                    return v;
                }
                if (c == 'n' && MatchLiteral("null"))
                {
                    JsonValue v;
                    v.type = JsonValue::Type::Null;
                    return v;
                }
                if (c == '-' || (c >= '0' && c <= '9'))
                {
                    return ParseNumber();
                }
                return std::nullopt;
            }

            std::string_view m_in;
            size_t m_pos{ 0 };
        };

        inline std::string JsonEscape(std::string_view text)
        {
            std::string out;
            out.reserve(text.size() + 8);
            out.push_back('"');
            for (char rawCh : text)
            {
                unsigned char ch = static_cast<unsigned char>(rawCh);
                switch (ch)
                {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (ch < 0x20)
                    {
                        out += "\\u00";
                        out.push_back(UpperHexChar(static_cast<uint8_t>(ch >> 4)));
                        out.push_back(UpperHexChar(static_cast<uint8_t>(ch & 0x0F)));
                    }
                    else
                    {
                        out.push_back(static_cast<char>(ch));
                    }
                    break;
                }
            }
            out.push_back('"');
            return out;
        }
    } // namespace Detail

    // MARK: - 信号源、设备短 ID、蓝牙地址与 ADB 地址规范化

    inline bool IsValidSourceId(int id) noexcept
    {
        for (int valid : kValidSourceIds)
        {
            if (valid == id) return true;
        }
        return false;
    }

    // 显示器有效输入源位掩码（与 Android MiDisplayBLE STATE `inputs` 数组对应）：
    // bit0=DP(29) bit1=HDMI 1(23) bit2=HDMI 2(24) bit3=USB-C(30)。
    inline constexpr uint8_t kInputMaskDp = 1u << 0;
    inline constexpr uint8_t kInputMaskHdmi1 = 1u << 1;
    inline constexpr uint8_t kInputMaskHdmi2 = 1u << 2;
    inline constexpr uint8_t kInputMaskUsbc = 1u << 3;
    // 默认仅 DP / HDMI 1 / HDMI 2（Redmi G Pro 27U 无 USB-C 视频输入，不含幽灵 USB-C 30）
    inline constexpr uint8_t kDefaultSupportedInputsMask = 0x07;
    inline constexpr std::array<int, 3> kDefaultPhysicalSourceIds = { 29, 23, 24 };

    // 未知 source ID 返回 0
    inline constexpr uint8_t SourceIdToMaskBit(int id) noexcept
    {
        switch (id)
        {
        case 29: return kInputMaskDp;
        case 23: return kInputMaskHdmi1;
        case 24: return kInputMaskHdmi2;
        case 30: return kInputMaskUsbc;
        default: return 0;
        }
    }

    // mask == 0（未知 / 未上报）按默认掩码 0x07 处理
    inline constexpr bool IsSourceSupportedByMask(int id, uint8_t mask) noexcept
    {
        uint8_t effective = mask == 0 ? kDefaultSupportedInputsMask : mask;
        uint8_t bit = SourceIdToMaskBit(id);
        return bit != 0 && (effective & bit) != 0;
    }

    // 规范化 8 位十六进制蓝牙设备短 ID（兼容 A3F9-1C02 / a3:f9:1c:02 / 首尾空白）
    inline std::optional<std::string> NormalizeDeviceId(std::string_view raw)
    {
        auto trimmed = Detail::TrimAscii(raw);
        std::string cleaned;
        cleaned.reserve(8);
        for (char ch : trimmed)
        {
            if (ch == '-' || ch == ':' || ch == ' ') continue;
            int nib = Detail::HexNibble(ch);
            if (nib < 0) return std::nullopt;
            cleaned.push_back(Detail::UpperHexChar(static_cast<uint8_t>(nib)));
            if (cleaned.size() > 8) return std::nullopt;
        }
        if (cleaned.size() != 8) return std::nullopt;
        return cleaned;
    }

    inline std::string FormatDeviceId(std::string_view id)
    {
        auto normalized = NormalizeDeviceId(id);
        if (!normalized) return std::string(id);
        return normalized->substr(0, 4) + "-" + normalized->substr(4, 4);
    }

    // 解析 BLE Scan Response Service Data 中 4 字节设备短 ID（返回 8 位大写十六进制）
    inline std::optional<std::string> DecodeDeviceId(uint8_t const* data, size_t len)
    {
        if (!data || len != 4) return std::nullopt;
        std::string out;
        out.reserve(8);
        for (size_t i = 0; i < 4; ++i)
        {
            out.push_back(Detail::UpperHexChar(static_cast<uint8_t>(data[i] >> 4)));
            out.push_back(Detail::UpperHexChar(static_cast<uint8_t>(data[i] & 0x0F)));
        }
        return out;
    }

    inline std::optional<std::string> DecodeDeviceId(std::vector<uint8_t> const& data)
    {
        return DecodeDeviceId(data.data(), data.size());
    }

    // 检查 BLE AD Section（0x06/0x07 128-bit Service UUIDs 或 0x21 128-bit Service Data）是否携带 MonitorSwitch 服务 UUID
    inline bool AdSectionContainsMonitorService(uint8_t adType, uint8_t const* data, size_t len) noexcept
    {
        if (!data) return false;
        if (adType == kAdTypeIncompleteUuids128 || adType == kAdTypeCompleteUuids128)
        {
            if (len < 16 || (len % 16) != 0) return false;
            for (size_t offset = 0; offset < len; offset += 16)
            {
                if (std::equal(kServiceUuidWireLe.begin(), kServiceUuidWireLe.end(), data + offset))
                    return true;
            }
            return false;
        }
        if (adType == kAdTypeServiceData128)
        {
            return len >= 16 && std::equal(kServiceUuidWireLe.begin(), kServiceUuidWireLe.end(), data);
        }
        return false;
    }

    // 从 BLE AD Section 提取 8 位十六进制设备短 ID（与 Android BleControlService ScanResponse 0x21 ServiceData 100% 对齐）
    inline std::optional<std::string> ExtractDeviceIdFromAdSection(uint8_t adType, uint8_t const* data, size_t len)
    {
        if (!data) return std::nullopt;
        if (adType == kAdTypeServiceData128)
        {
            if (len == 20 && std::equal(kServiceUuidWireLe.begin(), kServiceUuidWireLe.end(), data))
            {
                return DecodeDeviceId(data + 16, 4);
            }
            return std::nullopt;
        }
        if (adType == kAdTypeManufacturerData)
        {
            // 兼容自定义厂商数据携带 ServiceUUID(16B LE) + 4B 短 ID 的测试/扩展场景
            if (len == 20 && std::equal(kServiceUuidWireLe.begin(), kServiceUuidWireLe.end(), data))
            {
                return DecodeDeviceId(data + 16, 4);
            }
        }
        return std::nullopt;
    }

    inline std::string FormatBluetoothAddress(uint64_t address)
    {
        address &= 0xFFFFFFFFFFFFULL;
        if (address == 0) return {};
        std::string out;
        out.reserve(17);
        for (int i = 5; i >= 0; --i)
        {
            if (i != 5) out.push_back(':');
            uint8_t byte = static_cast<uint8_t>((address >> (i * 8)) & 0xFF);
            out.push_back(Detail::UpperHexChar(static_cast<uint8_t>(byte >> 4)));
            out.push_back(Detail::UpperHexChar(static_cast<uint8_t>(byte & 0x0F)));
        }
        return out;
    }

    inline std::optional<uint64_t> ParseBluetoothAddress(std::string_view raw) noexcept
    {
        auto trimmed = Detail::TrimAscii(raw);
        if (trimmed.empty()) return std::nullopt;
        uint64_t value = 0;
        int nibbles = 0;
        for (char ch : trimmed)
        {
            if (ch == ':' || ch == '-' || ch == ' ') continue;
            int nib = Detail::HexNibble(ch);
            if (nib < 0) return std::nullopt;
            value = (value << 4) | static_cast<uint64_t>(nib);
            if (++nibbles > 12) return std::nullopt;
        }
        if (nibbles != 12 || value == 0) return std::nullopt;
        return value;
    }

    inline std::string NormalizeBluetoothAddress(std::string_view raw)
    {
        auto parsed = ParseBluetoothAddress(raw);
        return parsed ? FormatBluetoothAddress(*parsed) : std::string{};
    }

    // 规范化 IPv4[:端口]（裸 IP 自动补 :5555）
    inline std::optional<std::string> NormalizeAdbAddress(std::string_view raw)
    {
        auto addr = Detail::TrimAscii(raw);
        if (addr.empty()) return std::nullopt;
        auto colon = addr.find(':');
        if (colon != std::string_view::npos && addr.find(':', colon + 1) != std::string_view::npos)
            return std::nullopt;
        auto host = addr.substr(0, colon);
        auto portText = (colon == std::string_view::npos) ? std::string_view("5555") : addr.substr(colon + 1);
        if (portText.empty() || portText.size() > 5) return std::nullopt;
        for (char ch : portText)
        {
            if (ch < '0' || ch > '9') return std::nullopt;
        }
        auto port = Detail::ParseDecimalInt(portText, 1, 65535);
        if (!port) return std::nullopt;

        size_t begin = 0;
        std::string normalized;
        for (int octet = 0; octet < 4; ++octet)
        {
            auto dot = host.find('.', begin);
            if ((octet < 3) != (dot != std::string_view::npos)) return std::nullopt;
            auto part = host.substr(begin, dot == std::string_view::npos ? std::string_view::npos : dot - begin);
            if (part.empty() || part.size() > 3) return std::nullopt;
            for (char ch : part)
            {
                if (ch < '0' || ch > '9') return std::nullopt;
            }
            auto val = Detail::ParseDecimalInt(part, 0, 255);
            if (!val) return std::nullopt;
            if (octet > 0) normalized.push_back('.');
            normalized += std::to_string(*val);
            begin = dot + 1;
        }
        normalized.push_back(':');
        normalized += std::to_string(*port);
        return normalized;
    }

    inline int NormalizeRssi(int rawRssi) noexcept
    {
        return rawRssi == 127 ? -99 : rawRssi;
    }

    // 扫描发现结果：合并同一蓝牙地址的广播包与扫描响应包（避免无短 ID 的主广播包冲掉已识别的短 ID）
    struct DiscoveredBleDevice
    {
        uint64_t bluetoothAddress{ 0 };
        std::optional<std::string> deviceId;
        std::string name;
        int rssi{ -99 };
        uint64_t lastSeenMs{ 0 };

        std::string AddressString() const
        {
            return FormatBluetoothAddress(bluetoothAddress);
        }

        std::string DisplayName() const
        {
            auto trimmed = Detail::TrimAscii(name);
            return trimmed.empty() ? std::string(kDefaultMonitorName) : std::string(trimmed);
        }

        DiscoveredBleDevice MergedOver(DiscoveredBleDevice const* previous) const
        {
            DiscoveredBleDevice merged = *this;
            merged.rssi = NormalizeRssi(rssi);
            if (merged.deviceId)
            {
                merged.deviceId = NormalizeDeviceId(*merged.deviceId);
            }
            if (previous && previous->bluetoothAddress == bluetoothAddress)
            {
                if (!merged.deviceId && previous->deviceId)
                {
                    merged.deviceId = previous->deviceId;
                }
                if (Detail::TrimAscii(merged.name).empty() && !Detail::TrimAscii(previous->name).empty())
                {
                    merged.name = previous->name;
                }
            }
            return merged;
        }

        bool operator==(DiscoveredBleDevice const& other) const = default;
    };

    inline constexpr uint64_t kDiscoveredPruneAgeMs = 60000ULL;
    inline constexpr uint64_t kFailedAddressDeprioritizeMs = 15000ULL;

    // 清理超过 maxAgeMs 未再收到广播的陈旧扫描缓存条目，返回清除条目数
    inline size_t PruneStaleDiscoveredDevices(
        std::unordered_map<uint64_t, DiscoveredBleDevice>& discovered,
        uint64_t nowMs,
        uint64_t maxAgeMs = kDiscoveredPruneAgeMs) noexcept
    {
        size_t removed = 0;
        for (auto it = discovered.begin(); it != discovered.end(); )
        {
            auto const& item = it->second;
            if (nowMs > item.lastSeenMs && (nowMs - item.lastSeenMs) > maxAgeMs)
            {
                it = discovered.erase(it);
                ++removed;
            }
            else
            {
                ++it;
            }
        }
        return removed;
    }

    // 按新鲜度（lastSeenMs >= minLastSeenMs）、失败短期降权与 RSSI 从扫描缓存中挑选最佳目标蓝牙地址：
    // - 严格忽略 minLastSeenMs 之前的历史缓存（100% 免疫已轮换的旧 RPA 死地址）
    // - 处于近期失败降权期的地址仅降权而不拉黑（唯一活跃候选仍立即选中，避免未换 MAC 的设备被锁死）
    template <typename ClaimedPred, typename ReservedPred>
    inline std::optional<uint64_t> SelectDiscoveredBleAddress(
        std::unordered_map<uint64_t, DiscoveredBleDevice> const& discovered,
        std::string_view targetDeviceId,
        std::optional<uint64_t> preferredAddress,
        uint64_t minLastSeenMs,
        std::unordered_set<uint64_t> const& rejectedAddresses,
        ClaimedPred&& claimedByOther,
        ReservedPred&& deviceIdReservedByOther,
        std::unordered_map<uint64_t, uint64_t> const& recentlyFailedAddresses,
        uint64_t nowMs)
    {
        auto isDeprioritized = [&](uint64_t addr) noexcept -> bool {
            auto it = recentlyFailedAddresses.find(addr);
            return it != recentlyFailedAddresses.end() && nowMs < it->second;
        };

        auto isBetterCandidate = [](bool candDeprioritized, int candRssi, uint64_t candAddr,
                                    bool bestDeprioritized, int bestRssi, uint64_t bestAddr) noexcept -> bool {
            if (candDeprioritized != bestDeprioritized)
            {
                return !candDeprioritized;
            }
            if (candRssi != bestRssi)
            {
                return candRssi > bestRssi;
            }
            return candAddr < bestAddr;
        };

        // 1. 优先精确匹配持久化 8 位设备短 ID
        if (!targetDeviceId.empty())
        {
            std::optional<uint64_t> best;
            bool bestDeprioritized = true;
            int bestRssi = -999;
            for (auto const& kv : discovered)
            {
                auto const& item = kv.second;
                if (item.lastSeenMs < minLastSeenMs) continue;
                if (rejectedAddresses.count(item.bluetoothAddress) > 0) continue;
                if (claimedByOther(item.bluetoothAddress)) continue;
                if (item.deviceId && *item.deviceId == targetDeviceId)
                {
                    bool deprioritized = isDeprioritized(item.bluetoothAddress);
                    if (!best || isBetterCandidate(deprioritized, item.rssi, item.bluetoothAddress,
                                                   bestDeprioritized, bestRssi, *best))
                    {
                        best = item.bluetoothAddress;
                        bestDeprioritized = deprioritized;
                        bestRssi = item.rssi;
                    }
                }
            }
            return best;
        }

        // 2. 未指定短 ID 时优先匹配记住的蓝牙地址（同样必须满足新鲜度要求）
        if (preferredAddress &&
            rejectedAddresses.count(*preferredAddress) == 0 &&
            !claimedByOther(*preferredAddress))
        {
            auto it = discovered.find(*preferredAddress);
            if (it != discovered.end() && it->second.lastSeenMs >= minLastSeenMs)
            {
                return *preferredAddress;
            }
        }

        // 3. 兼容旧版无短 ID APK：选择未降权且信号最强、未被其他会话预留的活跃设备
        std::optional<uint64_t> fallback;
        bool bestDeprioritized = true;
        int bestRssi = -999;
        for (auto const& kv : discovered)
        {
            auto const& item = kv.second;
            if (item.lastSeenMs < minLastSeenMs) continue;
            if (rejectedAddresses.count(item.bluetoothAddress) > 0) continue;
            if (claimedByOther(item.bluetoothAddress)) continue;
            if (item.deviceId && deviceIdReservedByOther(*item.deviceId)) continue;
            bool deprioritized = isDeprioritized(item.bluetoothAddress);
            if (!fallback || isBetterCandidate(deprioritized, item.rssi, item.bluetoothAddress,
                                               bestDeprioritized, bestRssi, *fallback))
            {
                fallback = item.bluetoothAddress;
                bestDeprioritized = deprioritized;
                bestRssi = item.rssi;
            }
        }
        return fallback;
    }

    // MARK: - BLE 命令编解码与行缓冲

    inline bool IsValidToken(std::string_view token) noexcept
    {
        if (token.empty() || token.size() > kMaxTokenBytes) return false;
        for (char rawByte : token)
        {
            unsigned char byte = static_cast<unsigned char>(rawByte);
            if (byte < 32 || byte == 127) return false;
        }
        return true;
    }

    // MARK: - 画面模式与 MiniLED 精密控光（Redmi G Pro 27U 实测映射，与 macOS Device.swift 逐数一致）

    enum class LocalDimmingLevel : int
    {
        Off = 0,
        Low = 1,
        Medium = 2,
        High = 3,
    };

    inline std::optional<LocalDimmingLevel> ParseLocalDimming(int raw) noexcept
    {
        if (raw < 0 || raw > 3) return std::nullopt;
        return static_cast<LocalDimmingLevel>(raw);
    }

    inline std::optional<LocalDimmingLevel> ParseLocalDimmingText(std::string_view text) noexcept
    {
        auto trimmed = Detail::TrimAscii(text);
        auto value = Detail::ParseDecimalInt(trimmed, 0, 3);
        if (!value) return std::nullopt;
        return ParseLocalDimming(*value);
    }

    inline std::string_view LocalDimmingLabel(LocalDimmingLevel level) noexcept
    {
        switch (level)
        {
        case LocalDimmingLevel::Off: return "关";
        case LocalDimmingLevel::Low: return "低";
        case LocalDimmingLevel::Medium: return "中";
        case LocalDimmingLevel::High: return "高";
        }
        return "关";
    }

    enum class PictureMode : int
    {
        Unknown = -1,
        Standard = 0,
        Game = 1,
        Movie = 2,
    };

    inline constexpr std::array<int, 12> kStandardPictureRawValues = { 14, 69, 70, 71, 72, 73, 18, 30, 31, 32, 33, 34 };
    inline constexpr std::array<int, 13> kGamePictureRawValues = { 10, 64, 65, 66, 67, 68, 16, 25, 26, 27, 28, 29, 13 };
    inline constexpr std::array<int, 2> kMoviePictureRawValues = { 9, 17 };
    inline constexpr std::array<int, 25> kHdrPictureRawValues = {
        4, 5, 6, 13, 15, 16, 17, 18, 19, 22,
        25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35,
        55, 59, 61, 76,
    };
    inline constexpr std::array<int, 6> kValidTargetPictureRawValues = { 14, 18, 10, 16, 9, 17 };

    namespace Detail
    {
        template <typename Container>
        inline bool ContainsInt(Container const& values, int raw) noexcept
        {
            return std::find(values.begin(), values.end(), raw) != values.end();
        }
    }

    inline PictureMode PictureModeFromRaw(int raw) noexcept
    {
        if (Detail::ContainsInt(kStandardPictureRawValues, raw)) return PictureMode::Standard;
        if (Detail::ContainsInt(kGamePictureRawValues, raw)) return PictureMode::Game;
        if (Detail::ContainsInt(kMoviePictureRawValues, raw)) return PictureMode::Movie;
        return PictureMode::Unknown;
    }

    inline bool IsHdrPictureModeRaw(int raw) noexcept
    {
        return Detail::ContainsInt(kHdrPictureRawValues, raw);
    }

    inline bool IsValidTargetPictureModeRaw(int raw) noexcept
    {
        return Detail::ContainsInt(kValidTargetPictureRawValues, raw);
    }

    // SDR/HDR 目标值：标准 14/18、游戏 10/16、电影 9/17；Unknown 返回 -1
    inline int TargetPictureModeRaw(PictureMode mode, bool isHdr) noexcept
    {
        switch (mode)
        {
        case PictureMode::Standard: return isHdr ? 18 : 14;
        case PictureMode::Game: return isHdr ? 16 : 10;
        case PictureMode::Movie: return isHdr ? 17 : 9;
        case PictureMode::Unknown: break;
        }
        return -1;
    }

    inline std::optional<int> ParsePictureModeRawText(std::string_view text) noexcept
    {
        return Detail::ParseDecimalInt(Detail::TrimAscii(text), 0, 999);
    }

    inline std::string_view PictureModeLabel(PictureMode mode) noexcept
    {
        switch (mode)
        {
        case PictureMode::Standard: return "标准";
        case PictureMode::Game: return "游戏";
        case PictureMode::Movie: return "电影";
        case PictureMode::Unknown: break;
        }
        return "";
    }

    // 折叠卡片摘要（UTF-8），如 "标准 · 控光中" / "HDR 游戏 · 控光高"
    inline std::string PictureSummary(PictureMode mode, bool isHdr, std::optional<LocalDimmingLevel> dimming)
    {
        std::string out;
        auto append = [&out](std::string const& part) {
            if (!out.empty()) out += " · ";
            out += part;
        };
        if (mode != PictureMode::Unknown)
        {
            std::string label(PictureModeLabel(mode));
            append(isHdr ? "HDR " + label : label);
        }
        else if (isHdr)
        {
            append("HDR");
        }
        if (dimming)
        {
            append("控光" + std::string(LocalDimmingLabel(*dimming)));
        }
        return out;
    }

    enum class CommandName
    {
        Auth,
        State,
        Source,
        Volume,
        Mute,
        Backlight,
        Ping,
        PicMode,
        Dimming,
        PortHost,
        HpdHold,
        HpdRelease,
        HpdPulse,
    };

    inline std::string_view CommandNameToString(CommandName cmd) noexcept
    {
        switch (cmd)
        {
        case CommandName::Auth: return "AUTH";
        case CommandName::State: return "STATE";
        case CommandName::Source: return "SOURCE";
        case CommandName::Volume: return "VOLUME";
        case CommandName::Mute: return "MUTE";
        case CommandName::Backlight: return "BACKLIGHT";
        case CommandName::Ping: return "PING";
        case CommandName::PicMode: return "PICMODE";
        case CommandName::Dimming: return "DIMMING";
        case CommandName::PortHost: return "PORT_HOST";
        case CommandName::HpdHold: return "HPD_HOLD";
        case CommandName::HpdRelease: return "HPD_RELEASE";
        case CommandName::HpdPulse: return "HPD_PULSE";
        }
        return "PING";
    }

    inline std::optional<CommandName> ParseCommandName(std::string_view raw) noexcept
    {
        if (raw == "AUTH") return CommandName::Auth;
        if (raw == "STATE") return CommandName::State;
        if (raw == "SOURCE") return CommandName::Source;
        if (raw == "VOLUME") return CommandName::Volume;
        if (raw == "MUTE") return CommandName::Mute;
        if (raw == "BACKLIGHT") return CommandName::Backlight;
        if (raw == "PING") return CommandName::Ping;
        if (raw == "PICMODE") return CommandName::PicMode;
        if (raw == "DIMMING") return CommandName::Dimming;
        if (raw == "PORT_HOST") return CommandName::PortHost;
        if (raw == "HPD_HOLD") return CommandName::HpdHold;
        if (raw == "HPD_RELEASE") return CommandName::HpdRelease;
        if (raw == "HPD_PULSE") return CommandName::HpdPulse;
        return std::nullopt;
    }

    struct Command
    {
        CommandName name{ CommandName::Ping };
        std::string tokenArg;
        int intArg{ 0 };
        bool showOsd{ false };
        std::string secondArg;
        int durationMs{};

        static Command Auth(std::string token)
        {
            return Command{ CommandName::Auth, std::move(token), 0, false, {} };
        }

        static Command State()
        {
            return Command{ CommandName::State, {}, 0, false, {} };
        }

        static Command Source(int sourceId)
        {
            return Command{ CommandName::Source, {}, sourceId, false, {} };
        }

        static Command HpdHold(int sourceId, int leaseMs)
        {
            return Command{ CommandName::HpdHold, {}, sourceId, false, {}, leaseMs };
        }

        static Command HpdRelease(int sourceId)
        {
            return Command{ CommandName::HpdRelease, {}, sourceId, false, {} };
        }

        static Command HpdPulse(int sourceId, int holdMs)
        {
            return Command{ CommandName::HpdPulse, {}, sourceId, false, {}, holdMs };
        }

        static Command Volume(int level, bool showOsd = false)
        {
            return Command{ CommandName::Volume, {}, level, showOsd, {} };
        }

        static Command Mute(bool showOsd = false)
        {
            return Command{ CommandName::Mute, {}, 0, showOsd, {} };
        }

        static Command Backlight(int level)
        {
            return Command{ CommandName::Backlight, {}, level, false, {} };
        }

        static Command Ping()
        {
            return Command{ CommandName::Ping, {}, 0, false, {} };
        }

        // targetRaw 必须是 SDR/HDR 目标值之一（14/18/10/16/9/17）
        static Command PicMode(int targetRaw)
        {
            return Command{ CommandName::PicMode, {}, targetRaw, false, {} };
        }

        // level: 0=关 1=低 2=中 3=高
        static Command Dimming(int level)
        {
            return Command{ CommandName::Dimming, {}, level, false, {} };
        }

        // 声明端口归属租约："PORT_HOST <source> <os> <hostId>\n"（source in {23,24,29,30}, os in {"mac","win"}）
        static Command PortHostClaim(int source, std::string_view os, std::string_view hostId)
        {
            return Command{ CommandName::PortHost, std::string(os), source, false, std::string(hostId) };
        }

        // 清除端口归属租约："PORT_HOST <source> clear <hostId>\n"（source == 0 或 {23,24,29,30}）
        static Command PortHostClear(int source, std::string_view hostId)
        {
            return Command{ CommandName::PortHost, "clear", source, false, std::string(hostId) };
        }

        std::optional<std::string> Encode() const
        {
            std::string line(CommandNameToString(name));
            switch (name)
            {
            case CommandName::Auth:
                if (!IsValidToken(tokenArg)) return std::nullopt;
                line.push_back(' ');
                line += tokenArg;
                break;
            case CommandName::Source:
                if (!IsValidSourceId(intArg)) return std::nullopt;
                line.push_back(' ');
                line += std::to_string(intArg);
                break;
            case CommandName::HpdHold:
            case CommandName::HpdPulse:
            case CommandName::HpdRelease:
                // The Android protocol accepts 0 for the current port. The
                // handoff worker always uses a verified, explicit port.
                if (intArg != 0 && !IsValidSourceId(intArg)) return std::nullopt;
                if (name == CommandName::HpdHold && (durationMs < 500 || durationMs > 15000)) return std::nullopt;
                if (name == CommandName::HpdPulse && (durationMs < 300 || durationMs > 5000)) return std::nullopt;
                line += " " + std::to_string(intArg);
                if (name != CommandName::HpdRelease) line += " " + std::to_string(durationMs);
                break;
            case CommandName::Volume:
                if (intArg < 0 || intArg > 100) return std::nullopt;
                line.push_back(' ');
                line += std::to_string(intArg);
                if (showOsd)
                {
                    line += " 1";
                }
                break;
            case CommandName::Mute:
                if (showOsd)
                {
                    line += " 1";
                }
                break;
            case CommandName::Backlight:
                if (intArg < 0 || intArg > 100) return std::nullopt; // 0 用于软熄屏
                line.push_back(' ');
                line += std::to_string(intArg);
                break;
            case CommandName::PicMode:
                if (!IsValidTargetPictureModeRaw(intArg)) return std::nullopt;
                line.push_back(' ');
                line += std::to_string(intArg);
                break;
            case CommandName::Dimming:
                if (intArg < 0 || intArg > 3) return std::nullopt;
                line.push_back(' ');
                line += std::to_string(intArg);
                break;
            case CommandName::PortHost:
            {
                auto normHostId = NormalizeHostId(secondArg);
                if (!normHostId) return std::nullopt;
                if (tokenArg == "clear")
                {
                    if (intArg != 0 && !IsValidSourceId(intArg)) return std::nullopt;
                }
                else if (tokenArg == "mac" || tokenArg == "win")
                {
                    if (!IsValidSourceId(intArg)) return std::nullopt;
                }
                else
                {
                    return std::nullopt;
                }
                line.push_back(' ');
                line += std::to_string(intArg);
                line.push_back(' ');
                line += tokenArg;
                line.push_back(' ');
                line += *normHostId;
                break;
            }
            case CommandName::State:
            case CommandName::Ping:
                break;
            }
            line.push_back('\n');
            if (line.size() > kMaxCommandFrameBytes) return std::nullopt;
            return line;
        }
    };

    inline std::optional<std::string> encodeVolume(int value, bool showOsd = false)
    {
        return Command::Volume(value, showOsd).Encode();
    }

    inline std::optional<std::string> encodeMute(bool showOsd = false)
    {
        return Command::Mute(showOsd).Encode();
    }

    class LineBuffer
    {
    public:
        struct AppendResult
        {
            bool ok{ true };
            std::vector<std::string> lines;
        };

        AppendResult Append(uint8_t const* data, size_t len)
        {
            AppendResult result;
            for (size_t i = 0; i < len; ++i)
            {
                uint8_t byte = data[i];
                if (byte == '\n')
                {
                    result.lines.push_back(std::move(m_pending));
                    m_pending.clear();
                }
                else if (m_pending.size() < kMaxLineBytes)
                {
                    m_pending.push_back(static_cast<char>(byte));
                }
                else
                {
                    m_pending.clear();
                    result.ok = false;
                    result.lines.clear();
                    return result;
                }
            }
            return result;
        }

        AppendResult Append(std::string_view chunk)
        {
            return Append(reinterpret_cast<uint8_t const*>(chunk.data()), chunk.size());
        }

        void Reset() noexcept
        {
            m_pending.clear();
        }

        size_t PendingSize() const noexcept
        {
            return m_pending.size();
        }

    private:
        std::string m_pending;
    };

    // 带主机 ID 的端口租约（STATE `portHosts`: {"23":"mac:0DDC4E64"}）
    struct BlePortLeaseInfo
    {
        ConnectedHostOS os{ ConnectedHostOS::None };
        std::string hostId;

        bool operator==(BlePortLeaseInfo const& other) const = default;
    };

    struct Response
    {
        bool ok{ false };
        CommandName cmd{ CommandName::Ping };
        std::optional<std::string> err;
        std::optional<std::string> deviceId;
        std::optional<int> source;
        std::optional<int> volume;
        std::optional<int> volumeMax;
        std::optional<bool> muted;
        std::optional<int> backlight;
        std::optional<int> pictureMode;   // 原始 picture_mode 值 0..999（兼容别名键 "pic"）
        std::optional<int> localDimming;  // 精密控光档位 0..3（兼容别名键 "ld"）
        // 可选端口主机归属表 {"29":"win","30":"mac"} 与硬件插入端口列表 [23,29]
        std::optional<std::unordered_map<int, ConnectedHostOS>> portHosts;
        std::optional<std::vector<int>> pluggedPorts;
        // 带 hostId 的端口租约明细（`portHosts` 优先，其次 `ports` 中的 "os:hostId" 形式）
        std::optional<std::unordered_map<int, BlePortLeaseInfo>> portLeaseDetails;
        // 显示器真实支持的输入源 ID（STATE `inputs` 数组，仅保留有效 source ID）
        std::optional<std::vector<int>> supportedInputs;

        bool operator==(Response const& other) const = default;

        // supportedInputs 转位掩码；未上报或无有效项时返回默认 0x07（DP / HDMI 1 / HDMI 2）
        uint8_t SupportedInputsMask() const noexcept
        {
            if (!supportedInputs.has_value()) return kDefaultSupportedInputsMask;
            uint8_t mask = 0;
            for (int id : *supportedInputs) mask |= SourceIdToMaskBit(id);
            return mask == 0 ? kDefaultSupportedInputsMask : mask;
        }

        // 解析单行 JSON 应答（忽略未知扩展键值，严格校验协议约束，与 macOS BleProtocol.Response.decode 完全一致）
        static std::optional<Response> Decode(std::string_view line)
        {
            Detail::JsonReader reader(line);
            auto doc = reader.ParseDocument();
            if (!doc || doc->type != Detail::JsonValue::Type::Object) return std::nullopt;

            auto const* okNode = doc->Find("ok");
            auto const* cmdNode = doc->Find("cmd");
            if (!okNode || okNode->type != Detail::JsonValue::Type::Bool) return std::nullopt;
            if (!cmdNode || cmdNode->type != Detail::JsonValue::Type::String) return std::nullopt;

            auto parsedCmd = ParseCommandName(cmdNode->strVal);
            if (!parsedCmd) return std::nullopt;

            Response resp;
            resp.ok = okNode->boolVal;
            resp.cmd = *parsedCmd;

            if (auto const* errNode = doc->Find("err"))
            {
                if (errNode->type == Detail::JsonValue::Type::String)
                {
                    resp.err = errNode->strVal;
                }
                else if (errNode->type != Detail::JsonValue::Type::Null)
                {
                    return std::nullopt;
                }
            }

            if (resp.ok)
            {
                if (resp.err.has_value()) return std::nullopt;
            }
            else
            {
                if (!resp.err.has_value() || resp.err->empty()) return std::nullopt;
            }

            if (auto const* idNode = doc->Find("deviceId"))
            {
                if (idNode->type == Detail::JsonValue::Type::String)
                {
                    auto normalized = NormalizeDeviceId(idNode->strVal);
                    if (!normalized) return std::nullopt;
                    resp.deviceId = std::move(*normalized);
                }
                else if (idNode->type != Detail::JsonValue::Type::Null)
                {
                    return std::nullopt;
                }
            }

            if (auto const* srcNode = doc->Find("source"))
            {
                if (srcNode->type == Detail::JsonValue::Type::Int)
                {
                    if (!IsValidSourceId(srcNode->intVal)) return std::nullopt;
                    resp.source = srcNode->intVal;
                }
                else if (srcNode->type != Detail::JsonValue::Type::Null)
                {
                    return std::nullopt;
                }
            }

            if (auto const* volNode = doc->Find("volume"))
            {
                if (volNode->type == Detail::JsonValue::Type::Int)
                {
                    if (volNode->intVal < 0 || volNode->intVal > 100) return std::nullopt;
                    resp.volume = volNode->intVal;
                }
                else if (volNode->type != Detail::JsonValue::Type::Null)
                {
                    return std::nullopt;
                }
            }

            if (auto const* maxNode = doc->Find("volumeMax"))
            {
                if (maxNode->type == Detail::JsonValue::Type::Int)
                {
                    if (maxNode->intVal != 100) return std::nullopt;
                    resp.volumeMax = maxNode->intVal;
                }
                else if (maxNode->type != Detail::JsonValue::Type::Null)
                {
                    return std::nullopt;
                }
            }

            if (auto const* mutedNode = doc->Find("muted"))
            {
                if (mutedNode->type == Detail::JsonValue::Type::Bool)
                {
                    resp.muted = mutedNode->boolVal;
                }
                else if (mutedNode->type != Detail::JsonValue::Type::Null)
                {
                    return std::nullopt;
                }
            }

            if (auto const* blNode = doc->Find("backlight"))
            {
                if (blNode->type == Detail::JsonValue::Type::Int)
                {
                    if (blNode->intVal < 0 || blNode->intVal > 100) return std::nullopt;
                    resp.backlight = blNode->intVal;
                }
                else if (blNode->type != Detail::JsonValue::Type::Null)
                {
                    return std::nullopt;
                }
            }

            auto const* picNode = doc->Find("pictureMode");
            if (!picNode || picNode->type == Detail::JsonValue::Type::Null) picNode = doc->Find("pic");
            if (picNode)
            {
                if (picNode->type == Detail::JsonValue::Type::Int)
                {
                    if (picNode->intVal < 0 || picNode->intVal > 999) return std::nullopt;
                    resp.pictureMode = picNode->intVal;
                }
                else if (picNode->type != Detail::JsonValue::Type::Null)
                {
                    return std::nullopt;
                }
            }

            auto const* ldNode = doc->Find("localDimming");
            if (!ldNode || ldNode->type == Detail::JsonValue::Type::Null) ldNode = doc->Find("ld");
            if (ldNode)
            {
                if (ldNode->type == Detail::JsonValue::Type::Int)
                {
                    if (ldNode->intVal < 0 || ldNode->intVal > 3) return std::nullopt;
                    resp.localDimming = ldNode->intVal;
                }
                else if (ldNode->type != Detail::JsonValue::Type::Null)
                {
                    return std::nullopt;
                }
            }

            // 解析 "ports" / "portHosts" 对象：值为 "mac" / "win" 或携带主机 ID 的 "mac:0DDC4E64"
            auto parseHostMap = [](Detail::JsonValue const& node,
                                   std::unordered_map<int, ConnectedHostOS>& osOut,
                                   std::unordered_map<int, BlePortLeaseInfo>& leaseOut) {
                for (auto const& kv : node.objectVal)
                {
                    auto src = Detail::ParseDecimalInt(kv.first, 0, 999);
                    if (!src || !IsValidSourceId(*src)) continue;
                    if (kv.second.type != Detail::JsonValue::Type::String) continue;
                    std::string_view raw = kv.second.strVal;
                    std::string_view osPart = raw;
                    std::string_view hostPart;
                    if (auto colon = raw.find(':'); colon != std::string_view::npos)
                    {
                        osPart = raw.substr(0, colon);
                        hostPart = raw.substr(colon + 1);
                    }
                    auto os = ParseHostOs(osPart);
                    if (!os) continue;
                    osOut[*src] = *os;
                    BlePortLeaseInfo info{ *os, {} };
                    if (!hostPart.empty())
                    {
                        if (auto normalized = NormalizeHostId(hostPart)) info.hostId = std::move(*normalized);
                    }
                    leaseOut[*src] = std::move(info);
                }
            };

            std::unordered_map<int, ConnectedHostOS> portsOs;
            std::unordered_map<int, BlePortLeaseInfo> portsLeases;
            bool hasPorts = false;
            if (auto const* portsNode = doc->Find("ports"))
            {
                if (portsNode->type == Detail::JsonValue::Type::Object)
                {
                    parseHostMap(*portsNode, portsOs, portsLeases);
                    hasPorts = true;
                }
                else if (portsNode->type != Detail::JsonValue::Type::Null)
                {
                    return std::nullopt;
                }
            }

            std::unordered_map<int, ConnectedHostOS> hostsOs;
            std::unordered_map<int, BlePortLeaseInfo> hostsLeases;
            bool hasPortHosts = false;
            if (auto const* hostsNode = doc->Find("portHosts"))
            {
                if (hostsNode->type == Detail::JsonValue::Type::Object)
                {
                    parseHostMap(*hostsNode, hostsOs, hostsLeases);
                    hasPortHosts = true;
                }
                else if (hostsNode->type != Detail::JsonValue::Type::Null)
                {
                    return std::nullopt;
                }
            }

            if (hasPorts)
            {
                resp.portHosts = portsOs;
            }
            else if (hasPortHosts)
            {
                resp.portHosts = hostsOs;
            }
            if (hasPorts || hasPortHosts)
            {
                // portHosts 优先；ports 中的 hostId 作补充（portHosts 条目缺 hostId 时从 ports 回填）
                auto merged = hostsLeases;
                for (auto& kv : portsLeases)
                {
                    auto it = merged.find(kv.first);
                    if (it == merged.end()) merged.emplace(kv.first, std::move(kv.second));
                    else if (it->second.hostId.empty() && it->second.os == kv.second.os)
                        it->second.hostId = std::move(kv.second.hostId);
                }
                resp.portLeaseDetails = std::move(merged);
            }

            if (auto const* inputsNode = doc->Find("inputs"))
            {
                if (inputsNode->type == Detail::JsonValue::Type::Array)
                {
                    std::vector<int> parsedInputs;
                    for (auto const& elem : inputsNode->arrayVal)
                    {
                        if (elem.type == Detail::JsonValue::Type::Int && IsValidSourceId(elem.intVal)
                            && std::find(parsedInputs.begin(), parsedInputs.end(), elem.intVal) == parsedInputs.end())
                        {
                            parsedInputs.push_back(elem.intVal);
                        }
                    }
                    resp.supportedInputs = std::move(parsedInputs);
                }
                else if (inputsNode->type != Detail::JsonValue::Type::Null)
                {
                    return std::nullopt;
                }
            }

            if (auto const* pluggedNode = doc->Find("plugged"))
            {
                if (pluggedNode->type == Detail::JsonValue::Type::Array)
                {
                    std::vector<int> parsedPlugged;
                    for (auto const& elem : pluggedNode->arrayVal)
                    {
                        if (elem.type == Detail::JsonValue::Type::Int && IsValidSourceId(elem.intVal))
                        {
                            if (std::find(parsedPlugged.begin(), parsedPlugged.end(), elem.intVal) == parsedPlugged.end())
                            {
                                parsedPlugged.push_back(elem.intVal);
                            }
                        }
                    }
                    resp.pluggedPorts = std::move(parsedPlugged);
                }
                else if (pluggedNode->type != Detail::JsonValue::Type::Null)
                {
                    return std::nullopt;
                }
            }

            return resp;
        }
    };

    // MARK: - 重连指数退避与 rate_limited 30s 锁定退避计算

    struct RetryBackoff
    {
        int waitMs{ kInitialRetryBackoffMs };
        int nextBackoffMs{ kInitialRetryBackoffMs * 2 };
    };

    inline RetryBackoff ComputeRetryBackoffMs(
        int currentBackoffMs,
        std::optional<std::string_view> errorCode = std::nullopt) noexcept
    {
        int clamped = std::clamp(currentBackoffMs, kInitialRetryBackoffMs, kMaxRetryBackoffMs);
        int next = std::min(clamped * 2, kMaxRetryBackoffMs);
        if (errorCode && *errorCode == kRateLimitedError)
        {
            return RetryBackoff{ kRateLimitedBackoffMs, next };
        }
        return RetryBackoff{ clamped, next };
    }

    // MARK: - BLE / ADB 双通道延迟择优与故障转移路由（与 macOS TransportRouter 100% 对齐）

    enum class TransportKind
    {
        Bluetooth,
        Adb,
    };

    struct TransportHealth
    {
        bool configured{ false };
        bool online{ false };
        std::optional<int> latencyMs{};
        std::string detail{};

        bool operator==(TransportHealth const& other) const = default;
    };

    struct TransportSelection
    {
        std::optional<TransportKind> primary{};
        std::optional<TransportKind> standbyOnline{};
        std::optional<TransportKind> configuredBackup{};

        bool IsOnline() const noexcept { return primary.has_value(); }
        bool operator==(TransportSelection const& other) const = default;
    };

    // MARK: - BLE 失败后的回退决策（对齐 macOS TransportRouter.decideBleFallback）

    enum class BleFallbackAction
    {
        // 无需回退（BLE 已正常处理，或无可用备用通道）
        None,
        // BLE 通信断连/超时：标记 BLE 故障并切换至在线 ADB
        FailoverToAdb,
        // 旧版 APK 不识别新增指令/参数：保持 BLE 在线，仅本次指令回退 ADB 执行
        FallbackViaAdbKeepingBle,
    };

    inline constexpr std::string_view kUnknownCommandError = "unknown_command";
    inline constexpr std::string_view kUnknownCmdError = "unknown_cmd";

    inline bool IsUnknownCommandError(std::optional<std::string> const& err) noexcept
    {
        return err && (*err == kUnknownCommandError || *err == kUnknownCmdError);
    }

    // response == nullopt 表示断连/超时。newParamRequest 为 true 表示本次请求携带旧 APK 不支持的新参数
    // （如 BACKLIGHT 0），此时 invalid_argument 同样视为旧 APK 不兼容并回退 ADB（不把 BLE 判死离线）。
    // PICMODE / DIMMING 回包的 invalid_argument 一律视为旧 APK 不兼容。
    inline BleFallbackAction DecideBleFallback(
        std::optional<Response> const& response,
        TransportHealth const& adb,
        bool newParamRequest = false) noexcept
    {
        bool adbReady = adb.configured && adb.online;
        if (!response) return adbReady ? BleFallbackAction::FailoverToAdb : BleFallbackAction::None;
        if (response->ok) return BleFallbackAction::None;

        bool legacyApk = IsUnknownCommandError(response->err);
        if (!legacyApk && response->err && *response->err == kInvalidArgumentError)
        {
            legacyApk = newParamRequest ||
                response->cmd == CommandName::PicMode ||
                response->cmd == CommandName::Dimming;
        }
        if (legacyApk) return adbReady ? BleFallbackAction::FallbackViaAdbKeepingBle : BleFallbackAction::None;
        return BleFallbackAction::None;
    }

    namespace TransportRouter
    {
        using ::BleProtocol::BleFallbackAction;
        using ::BleProtocol::DecideBleFallback;

        inline TransportSelection Select(
            TransportHealth const& bluetooth,
            TransportHealth const& adb,
            std::optional<TransportKind> failedPrimary = std::nullopt) noexcept
        {
            bool bleReady = bluetooth.configured && bluetooth.online && failedPrimary != TransportKind::Bluetooth;
            bool adbReady = adb.configured && adb.online && failedPrimary != TransportKind::Adb;

            std::optional<TransportKind> primary;
            if (bleReady && adbReady)
            {
                if (bluetooth.latencyMs.has_value() && adb.latencyMs.has_value())
                {
                    // 两者均在线时选延迟更低者；延迟相同时优先蓝牙（免子进程开销）
                    primary = (*adb.latencyMs < *bluetooth.latencyMs)
                        ? TransportKind::Adb
                        : TransportKind::Bluetooth;
                }
                else
                {
                    // 蓝牙刚连上尚未完成首轮 PING 采样时仍优先蓝牙
                    primary = TransportKind::Bluetooth;
                }
            }
            else if (bleReady)
            {
                primary = TransportKind::Bluetooth;
            }
            else if (adbReady)
            {
                primary = TransportKind::Adb;
            }

            std::optional<TransportKind> standbyOnline;
            std::optional<TransportKind> configuredBackup;
            if (primary == TransportKind::Bluetooth)
            {
                if (adbReady) standbyOnline = TransportKind::Adb;
                if (adb.configured) configuredBackup = TransportKind::Adb;
            }
            else if (primary == TransportKind::Adb)
            {
                if (bleReady) standbyOnline = TransportKind::Bluetooth;
                if (bluetooth.configured) configuredBackup = TransportKind::Bluetooth;
            }

            return TransportSelection{ primary, standbyOnline, configuredBackup };
        }
    } // namespace TransportRouter

    // MARK: - 多显示器 Profile JSON 编解码与旧版单显示器无损迁移（纯函数）

    struct MonitorProfileData
    {
        std::string id;
        std::string name{ kDefaultMonitorName };
        bool bleEnabled{ false };
        std::string bleDeviceId;
        std::string bleToken{ kDefaultBleToken };
        std::string bleAddress;
        bool adbEnabled{ false };
        std::string adbAddress;
        // 持久化绑定的物理屏幕 stableKey（UTF-8）；缺省为空串，向后兼容旧版注册表 JSON
        std::string linkedDisplayKey;
        // 用户显式「互换对应」后置 true，自愈逻辑绝不撤销；缺省 false，向后兼容旧版注册表 JSON
        bool manualDisplayOverride{ false };
        // 最近一次在本机物理活跃时锁定的合法物理输入端口（23/24/29/30）；缺省为 nullopt，向后兼容旧版注册表 JSON
        std::optional<int> lastKnownLocalPort;

        std::string DisplayName() const
        {
            auto trimmed = Detail::TrimAscii(name);
            return trimmed.empty() ? std::string(kDefaultMonitorName) : std::string(trimmed);
        }

        std::optional<std::string> NormalizedAdbAddress() const
        {
            return NormalizeAdbAddress(adbAddress);
        }

        bool HasValidBle() const noexcept
        {
            return bleEnabled && IsValidToken(bleToken);
        }

        bool HasValidAdb() const
        {
            return adbEnabled && NormalizedAdbAddress().has_value();
        }

        bool HasAnyTransport() const
        {
            return HasValidBle() || HasValidAdb();
        }

        bool HasDualTransport() const
        {
            return HasValidBle() && HasValidAdb();
        }

        bool operator==(MonitorProfileData const& other) const = default;
    };

    inline std::string SerializeMonitorProfilesJson(std::vector<MonitorProfileData> const& profiles)
    {
        std::string out = "[";
        for (size_t i = 0; i < profiles.size(); ++i)
        {
            if (i > 0) out.push_back(',');
            auto const& p = profiles[i];
            auto normDevId = NormalizeDeviceId(p.bleDeviceId).value_or("");
            auto normBleAddr = NormalizeBluetoothAddress(p.bleAddress);
            out.push_back('{');
            out += "\"id\":" + Detail::JsonEscape(p.id);
            out += ",\"name\":" + Detail::JsonEscape(p.DisplayName());
            out += ",\"bleEnabled\":";
            out += p.bleEnabled ? "true" : "false";
            out += ",\"bleDeviceId\":" + Detail::JsonEscape(normDevId);
            out += ",\"bleToken\":" + Detail::JsonEscape(p.bleToken);
            out += ",\"bleAddress\":" + Detail::JsonEscape(normBleAddr);
            out += ",\"adbEnabled\":";
            out += p.adbEnabled ? "true" : "false";
            out += ",\"adbAddress\":" + Detail::JsonEscape(p.adbAddress);
            out += ",\"linkedDisplayKey\":" + Detail::JsonEscape(p.linkedDisplayKey);
            out += ",\"manualDisplayOverride\":";
            out += p.manualDisplayOverride ? "true" : "false";
            if (p.lastKnownLocalPort.has_value() && IsValidSourceId(*p.lastKnownLocalPort))
            {
                out += ",\"lastKnownLocalPort\":" + std::to_string(*p.lastKnownLocalPort);
            }
            out.push_back('}');
        }
        out.push_back(']');
        return out;
    }

    inline std::optional<std::vector<MonitorProfileData>> DeserializeMonitorProfilesJson(std::string_view json)
    {
        Detail::JsonReader reader(json);
        auto doc = reader.ParseDocument();
        if (!doc || doc->type != Detail::JsonValue::Type::Array) return std::nullopt;

        std::vector<MonitorProfileData> result;
        result.reserve(doc->arrayVal.size());
        for (auto const& item : doc->arrayVal)
        {
            if (item.type != Detail::JsonValue::Type::Object) return std::nullopt;
            MonitorProfileData p;
            if (auto const* n = item.Find("id"); n && n->type == Detail::JsonValue::Type::String)
                p.id = std::string(Detail::TrimAscii(n->strVal));
            if (p.id.empty()) return std::nullopt;

            if (auto const* n = item.Find("name"); n && n->type == Detail::JsonValue::Type::String)
                p.name = n->strVal;
            if (Detail::TrimAscii(p.name).empty())
                p.name = std::string(kDefaultMonitorName);

            if (auto const* n = item.Find("bleEnabled"); n && n->type == Detail::JsonValue::Type::Bool)
                p.bleEnabled = n->boolVal;

            if (auto const* n = item.Find("bleDeviceId"); n && n->type == Detail::JsonValue::Type::String)
                p.bleDeviceId = NormalizeDeviceId(n->strVal).value_or("");

            if (auto const* n = item.Find("bleToken"); n && n->type == Detail::JsonValue::Type::String)
                p.bleToken = n->strVal;

            if (auto const* n = item.Find("bleAddress"); n && n->type == Detail::JsonValue::Type::String)
                p.bleAddress = NormalizeBluetoothAddress(n->strVal);

            if (auto const* n = item.Find("adbEnabled"); n && n->type == Detail::JsonValue::Type::Bool)
                p.adbEnabled = n->boolVal;

            if (auto const* n = item.Find("adbAddress"); n && n->type == Detail::JsonValue::Type::String)
            {
                auto trimmed = Detail::TrimAscii(n->strVal);
                p.adbAddress = NormalizeAdbAddress(trimmed).value_or(std::string(trimmed));
            }

            if (auto const* n = item.Find("linkedDisplayKey"); n && n->type == Detail::JsonValue::Type::String)
                p.linkedDisplayKey = std::string(Detail::TrimAscii(n->strVal));

            if (auto const* n = item.Find("manualDisplayOverride"); n && n->type == Detail::JsonValue::Type::Bool)
                p.manualDisplayOverride = n->boolVal;

            if (auto const* n = item.Find("lastKnownLocalPort");
                n && n->type == Detail::JsonValue::Type::Int && IsValidSourceId(n->intVal))
            {
                p.lastKnownLocalPort = n->intVal;
            }

            result.push_back(std::move(p));
        }
        return result;
    }

    // 旧版单一注册表地址（兼容 DeviceAddress 与 AdbAddress）无损迁移为第一台显示器 Profile
    inline std::vector<MonitorProfileData> MigrateLegacySingleMonitor(
        std::optional<std::string_view> legacyDeviceAddress,
        std::optional<std::string_view> legacyAdbAddress,
        std::string_view generatedId)
    {
        std::string chosen;
        if (legacyDeviceAddress && !Detail::TrimAscii(*legacyDeviceAddress).empty())
        {
            auto trimmed = Detail::TrimAscii(*legacyDeviceAddress);
            chosen = NormalizeAdbAddress(trimmed).value_or(std::string(trimmed));
        }
        else if (legacyAdbAddress && !Detail::TrimAscii(*legacyAdbAddress).empty())
        {
            auto trimmed = Detail::TrimAscii(*legacyAdbAddress);
            chosen = NormalizeAdbAddress(trimmed).value_or(std::string(trimmed));
        }
        if (chosen.empty()) return {};

        MonitorProfileData profile;
        profile.id = generatedId.empty() ? "monitor-1" : std::string(generatedId);
        profile.name = std::string(kDefaultMonitorName);
        profile.bleEnabled = false;
        profile.bleToken = std::string(kDefaultBleToken);
        profile.adbEnabled = true;
        profile.adbAddress = std::move(chosen);
        return { std::move(profile) };
    }

    // MARK: - ADB 一键配对蓝牙纯函数辅助（与 macOS BleProvisioner 完全一致）

    namespace Provisioner
    {
        inline constexpr std::string_view kPackageName = "com.monitorswitch.ble";
        inline constexpr std::string_view kAccessibilityService =
            "com.monitorswitch.ble/.KeepAliveAccessibilityService";
        inline constexpr std::string_view kAccessibilityServiceFull =
            "com.monitorswitch.ble/com.monitorswitch.ble.KeepAliveAccessibilityService";

        inline std::string TokenToProvision(std::optional<std::string_view> existing, std::string_view freshRandomToken)
        {
            if (existing && !existing->empty() && *existing != kDefaultBleToken && IsValidToken(*existing))
            {
                return std::string(*existing);
            }
            return std::string(freshRandomToken);
        }

        inline std::string HexEncode(std::string_view text)
        {
            std::string out;
            out.reserve(text.size() * 2);
            for (char rawByte : text)
            {
                unsigned char byte = static_cast<unsigned char>(rawByte);
                out.push_back(Detail::LowerHexChar(static_cast<uint8_t>(byte >> 4)));
                out.push_back(Detail::LowerHexChar(static_cast<uint8_t>(byte & 0x0F)));
            }
            return out;
        }

        struct BroadcastParseResult
        {
            bool accepted{ false };
            std::optional<std::string> deviceId;
            // 新版 APK 返回 data="<deviceId>:<effectiveToken>"，复用显示器已有 Token（旧版无此字段）
            std::optional<std::string> effectiveToken;
        };

        // 解析 `am broadcast` 输出，例如 `Broadcast completed: result=-1, data="CB4E64FF"`
        inline BroadcastParseResult ParseBroadcastOutput(std::string_view output)
        {
            BroadcastParseResult res;
            res.accepted = output.find("result=-1") != std::string_view::npos;
            auto marker = output.find("data=\"");
            if (marker != std::string_view::npos)
            {
                auto rest = output.substr(marker + 6);
                auto endQuote = rest.find('"');
                if (endQuote != std::string_view::npos)
                {
                    auto payload = rest.substr(0, endQuote);
                    auto colon = payload.find(':');
                    if (colon == std::string_view::npos)
                    {
                        res.deviceId = NormalizeDeviceId(payload);
                    }
                    else
                    {
                        res.deviceId = NormalizeDeviceId(payload.substr(0, colon));
                        auto rawToken = payload.substr(colon + 1);
                        if (IsValidToken(rawToken)) res.effectiveToken = std::string(rawToken);
                    }
                }
            }
            return res;
        }

        // 把保活无障碍服务安全并入现有列表；返回 nullopt 表示已包含或含不安全字符而跳过
        inline std::optional<std::string> MergedAccessibilityServices(std::string_view current)
        {
            auto trimmed = Detail::TrimAscii(current);
            std::string_view existing = (trimmed.empty() || trimmed == "null") ? std::string_view{} : trimmed;

            size_t pos = 0;
            while (pos < existing.size())
            {
                auto next = existing.find(':', pos);
                auto item = existing.substr(pos, next == std::string_view::npos ? std::string_view::npos : next - pos);
                if (item == kAccessibilityService || item == kAccessibilityServiceFull)
                    return std::nullopt;
                if (next == std::string_view::npos) break;
                pos = next + 1;
            }

            for (char ch : existing)
            {
                bool safe = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                            (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' ||
                            ch == '/' || ch == ':' || ch == '$';
                if (!safe) return std::nullopt;
            }

            if (existing.empty()) return std::string(kAccessibilityService);
            return std::string(existing) + ":" + std::string(kAccessibilityService);
        }

        struct InstallFailure
        {
            bool signatureMismatch{ false };
            std::string detail;
        };

        inline InstallFailure ClassifyInstallFailure(std::string_view output)
        {
            if (output.find("INSTALL_FAILED_UPDATE_INCOMPATIBLE") != std::string_view::npos ||
                output.find("signatures do not match") != std::string_view::npos)
            {
                return InstallFailure{ true, "signature_mismatch" };
            }
            std::string lastNonEmpty = "未知错误";
            size_t pos = 0;
            while (pos < output.size())
            {
                auto nl = output.find('\n', pos);
                auto line = Detail::TrimAscii(output.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos));
                if (!line.empty()) lastNonEmpty = std::string(line);
                if (nl == std::string_view::npos) break;
                pos = nl + 1;
            }
            return InstallFailure{ false, std::move(lastNonEmpty) };
        }
    } // namespace Provisioner
} // namespace BleProtocol
