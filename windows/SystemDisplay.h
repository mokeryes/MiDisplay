#pragma once

// 跨平台物理显示器拓扑数据模型、空间方位标签、三级智能匹配引擎与 Gamma 消隐接口。
// 头文件零 Win32 依赖，可在 macOS (clang++ -std=c++20) 与 Windows (MSVC) 上直接编译和单元测试。

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace SystemDisplay
{
    struct Rect
    {
        int left{ 0 };
        int top{ 0 };
        int right{ 0 };
        int bottom{ 0 };

        int Width() const noexcept { return right - left; }
        int Height() const noexcept { return bottom - top; }
        double MidX() const noexcept { return static_cast<double>(left + right) * 0.5; }
        double MidY() const noexcept { return static_cast<double>(top + bottom) * 0.5; }

        bool Contains(int x, int y) const noexcept
        {
            return x >= left && x < right && y >= top && y < bottom;
        }

        bool operator==(Rect const& other) const = default;
    };

    // 将任意角度规范化为 0 / 90 / 180 / 270
    inline int NormalizeRotation(int rawDegrees) noexcept
    {
        int mod = ((rawDegrees % 360) + 360) % 360;
        return (((mod + 45) / 90) * 90) % 360;
    }

    namespace Detail
    {
        inline std::wstring_view TrimWide(std::wstring_view text) noexcept
        {
            size_t begin = 0;
            size_t end = text.size();
            while (begin < end && std::iswspace(static_cast<wint_t>(text[begin])) != 0) ++begin;
            while (end > begin && std::iswspace(static_cast<wint_t>(text[end - 1])) != 0) --end;
            return text.substr(begin, end - begin);
        }

        inline bool IsAsciiAlphaNum(wchar_t ch) noexcept
        {
            return (ch >= L'0' && ch <= L'9')
                || (ch >= L'A' && ch <= L'Z')
                || (ch >= L'a' && ch <= L'z');
        }

        inline bool IsAsciiAlpha(wchar_t ch) noexcept
        {
            return (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
        }

        inline bool IsAsciiHex(wchar_t ch) noexcept
        {
            return (ch >= L'0' && ch <= L'9')
                || (ch >= L'A' && ch <= L'F')
                || (ch >= L'a' && ch <= L'f');
        }

        inline wchar_t ToAsciiUpper(wchar_t ch) noexcept
        {
            return (ch >= L'a' && ch <= L'z') ? static_cast<wchar_t>(ch - L'a' + L'A') : ch;
        }

        inline bool EqualsAsciiIgnoreCase(std::wstring_view lhs, std::wstring_view rhs) noexcept
        {
            if (lhs.size() != rhs.size()) return false;
            for (size_t i = 0; i < lhs.size(); ++i)
            {
                if (ToAsciiUpper(lhs[i]) != ToAsciiUpper(rhs[i]))
                {
                    return false;
                }
            }
            return true;
        }

        inline bool StartsWithAsciiIgnoreCase(std::wstring_view text, std::wstring_view prefix) noexcept
        {
            if (text.size() < prefix.size()) return false;
            for (size_t i = 0; i < prefix.size(); ++i)
            {
                if (ToAsciiUpper(text[i]) != ToAsciiUpper(prefix[i]))
                {
                    return false;
                }
            }
            return true;
        }
    } // namespace Detail

    // 显示器物理视频传输协议族（供端口归属引擎筛选候选端口：HDMI -> {23,24}, DP -> {29,30}）
    enum class DisplayTransportFamily
    {
        Unknown = 0,
        Hdmi = 1,
        Dp = 2,
    };

    // 三级显示器控制后端分级（保留 100% 向后兼容）：
    // - None: 笔记本内置屏幕（始终放行给系统，绝不劫持）
    // - Smart: 白名单智能显示器（如 XMI27B3，沿用 BLE + ADB 双通道）
    // - Ddc: 通用外接显示器，支持 DDC/CI 硬件控制（VCP 0x10/0x12/0x62/0x8D/0x60/0xF4）
    // - SoftwareGamma: 通用外接显示器降级至 GDI Gamma LUT 软件调光（0..100）
    enum class DisplayBackendKind : int
    {
        None = 0,
        Smart = 1,
        Ddc = 2,
        SoftwareGamma = 3,
    };

    // 五级显示控制能力分层（Tier 0 ~ Tier 4，与 macOS 统一能力总线对齐）：
    // - Tier0BuiltinWmi: 笔记本内置屏 WMI (WmiMonitorBrightnessMethods) + \\.\LCD IOCTL 回退
    // - Tier1Smart: 白名单智能显示器（BLE + ADB）
    // - Tier2Ddc: 通用外接显示器硬件 DDC/CI（含克隆模式全句柄广播、0x12 对比度、16-bit/0xF4 切源）
    // - Tier3SoftwareGamma: 仅限 SDR 且 SetDeviceGammaRamp 可用的 GDI Gamma LUT 软件调光
    // - Tier4AlphaOverlay: HDR / Gamma 失败 / DisplayLink 或虚拟屏兜底的点击穿透黑色 Alpha 遮罩调光
    enum class DisplayControlTier : int
    {
        Tier0BuiltinWmi = 0,
        Tier1Smart = 1,
        Tier2Ddc = 2,
        Tier3SoftwareGamma = 3,
        Tier4AlphaOverlay = 4,
    };

    struct DisplayControlCapabilities
    {
        bool wmiBrightnessAvailable{ true };  // 笔记本内屏默认优先走 Tier 0 WMI/IOCTL
        bool ddcSupported{ false };           // 外接屏是否支持硬件 DDC/CI
        bool forceSoftwareDimming{ false };   // 用户强制走软件调光
        bool advancedColorEnabled{ false };   // 目标屏是否开启 HDR
        bool gammaRampFailed{ false };        // SetDeviceGammaRamp 是否返回 FALSE
        bool isDisplayLinkOrVirtual{ false }; // 是否为 DisplayLink / 虚拟驱动屏
        bool forceAlphaOverlay{ false };      // 显式强制 Tier 4
    };

    // 智能显示器 EDID 白名单目录（仅白名单内的智能显示器允许配置/接管/消隐，普通外接屏一律只读隔离）
    struct SmartMonitorCatalog
    {
        // 目前已支持的智能显示器 PnP 7 位 EDID 硬件 ID 列表：
        // - XMI27B3: Redmi G Pro 27U (4K MiniLED)
        static constexpr std::array<std::wstring_view, 1> kSupportedHardwareIds = {
            L"XMI27B3",
        };

        // 从 Windows PnP monitorDevicePath / 实例路径中提取 7 位 EDID Vendor+Product 硬件 ID（规范化大写）。
        // 例：L"\\\\?\\DISPLAY#XMI27B3#5&1a2b3c&0&UID4352#{e6f07b5f-...}" -> L"XMI27B3"
        //     L"\\\\?\\DISPLAY#XMI27B2#..." -> L"XMI27B2"
        //     L"\\\\.\\DISPLAY1" -> L""
        static std::wstring ExtractEdidHardwareId(std::wstring_view stableKey)
        {
            static constexpr std::wstring_view kDisplay = L"DISPLAY";
            size_t const n = stableKey.size();
            if (n < kDisplay.size() + 1 + 7)
            {
                return {};
            }

            for (size_t i = 0; i + kDisplay.size() < n; ++i)
            {
                if (i > 0)
                {
                    wchar_t prev = stableKey[i - 1];
                    if (prev != L'\\' && prev != L'/' && prev != L'?' && prev != L'#')
                    {
                        continue;
                    }
                }

                bool matchedPrefix = true;
                for (size_t k = 0; k < kDisplay.size(); ++k)
                {
                    if (Detail::ToAsciiUpper(stableKey[i + k]) != kDisplay[k])
                    {
                        matchedPrefix = false;
                        break;
                    }
                }
                if (!matchedPrefix) continue;

                wchar_t sep = stableKey[i + kDisplay.size()];
                if (sep != L'#' && sep != L'\\') continue;

                size_t tokenStart = i + kDisplay.size() + 1;
                size_t tokenEnd = tokenStart;
                while (tokenEnd < n
                    && stableKey[tokenEnd] != L'#'
                    && stableKey[tokenEnd] != L'\\'
                    && stableKey[tokenEnd] != L'/')
                {
                    ++tokenEnd;
                }

                size_t tokenLen = tokenEnd - tokenStart;
                if (tokenLen != 7) continue;

                bool valid = true;
                for (size_t k = 0; k < 3; ++k)
                {
                    if (!Detail::IsAsciiAlpha(stableKey[tokenStart + k]))
                    {
                        valid = false;
                        break;
                    }
                }
                for (size_t k = 3; valid && k < 7; ++k)
                {
                    if (!Detail::IsAsciiHex(stableKey[tokenStart + k]))
                    {
                        valid = false;
                        break;
                    }
                }
                if (!valid) continue;

                std::wstring result;
                result.reserve(7);
                for (size_t k = 0; k < 7; ++k)
                {
                    result.push_back(Detail::ToAsciiUpper(stableKey[tokenStart + k]));
                }
                return result;
            }
            return {};
        }

        static bool IsSupportedSmartMonitor(std::wstring_view stableKey)
        {
            std::wstring hwId = ExtractEdidHardwareId(stableKey);
            if (hwId.empty()) return false;
            for (auto const& supported : kSupportedHardwareIds)
            {
                if (hwId == supported) return true;
            }
            return false;
        }
    };

    inline constexpr uint64_t PackAdapterLuid(uint32_t lowPart, int32_t highPart) noexcept
    {
        return (static_cast<uint64_t>(static_cast<uint32_t>(highPart)) << 32)
            | static_cast<uint64_t>(lowPart);
    }

    // 从 7 位规范化 PnP 硬件 ID（如 L"XMI27B3"）反解 Windows 原生小端 edidManufactureId (0xA961) 与 edidProductCodeId (0x27B3)
    inline bool TryEncodeEdidHardwareIdToRawIds(
        std::wstring_view hwId,
        uint16_t& outManufId,
        uint16_t& outProdId) noexcept
    {
        outManufId = 0u;
        outProdId = 0u;
        if (hwId.size() != 7u) return false;
        uint16_t c[3]{};
        for (size_t i = 0u; i < 3u; ++i)
        {
            wchar_t const up = Detail::ToAsciiUpper(hwId[i]);
            if (up < L'A' || up > L'Z') return false;
            c[i] = static_cast<uint16_t>(up - L'A' + 1);
        }
        uint16_t prod = 0u;
        for (size_t i = 3u; i < 7u; ++i)
        {
            wchar_t const ch = hwId[i];
            uint16_t nibble = 0u;
            if (ch >= L'0' && ch <= L'9') nibble = static_cast<uint16_t>(ch - L'0');
            else if (ch >= L'A' && ch <= L'F') nibble = static_cast<uint16_t>(ch - L'A' + 10);
            else if (ch >= L'a' && ch <= L'f') nibble = static_cast<uint16_t>(ch - L'a' + 10);
            else return false;
            prod = static_cast<uint16_t>((prod << 4) | nibble);
        }
        uint16_t const manufBe = static_cast<uint16_t>((c[0] << 10) | (c[1] << 5) | c[2]);
        // EDID bytes[8..9] 为大端存储，Windows DISPLAYCONFIG_TARGET_DEVICE_NAME::edidManufactureId 按小端 WORD 读取
        outManufId = static_cast<uint16_t>((manufBe >> 8) | (manufBe << 8));
        outProdId = prod;
        return true;
    }

    struct EdidPhysicalInfo
    {
        double widthMm{ 0.0 };
        double heightMm{ 0.0 };
        uint32_t serialNumber{ 0 };
        int manufactureWeek{ 0 };
        int manufactureYear{ 0 };
        uint16_t edidManufactureId{ 0 }; // 原生小端 WORD: edid[8] | (edid[9] << 8)
        uint16_t edidProductCodeId{ 0 }; // 原生小端 WORD: edid[10] | (edid[11] << 8)
    };

    // 解析标准 128B+ EDID 二进制块，提取 16-bit 厂商/产品 ID（bytes[8..11]）、32-bit 小端序列号（bytes[12..15]）、出厂周/年（bytes[16..17]）与物理尺寸（mm）。
    // 优先读取 DTD1 12-bit 精确毫米尺寸（bytes[66..68]），若无效回退基本参数厘米值（bytes[21..22] * 10）。
    inline EdidPhysicalInfo ParseEdidPhysicalInfo(uint8_t const* edid, size_t len) noexcept
    {
        EdidPhysicalInfo out{};
        if (!edid || len < 72)
        {
            return out;
        }
        // 标准 EDID 8 字节魔数头：00 FF FF FF FF FF FF 00
        static constexpr std::array<uint8_t, 8> kEdidMagic = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
        bool headerOk = true;
        for (size_t i = 0; i < 8; ++i)
        {
            if (edid[i] != kEdidMagic[i])
            {
                headerOk = false;
                break;
            }
        }
        if (!headerOk)
        {
            return out;
        }

        out.edidManufactureId = static_cast<uint16_t>(
            static_cast<uint16_t>(edid[8]) | static_cast<uint16_t>(static_cast<uint16_t>(edid[9]) << 8));
        out.edidProductCodeId = static_cast<uint16_t>(
            static_cast<uint16_t>(edid[10]) | static_cast<uint16_t>(static_cast<uint16_t>(edid[11]) << 8));

        out.serialNumber =
            static_cast<uint32_t>(edid[12])
            | (static_cast<uint32_t>(edid[13]) << 8)
            | (static_cast<uint32_t>(edid[14]) << 16)
            | (static_cast<uint32_t>(edid[15]) << 24);

        if (edid[16] >= 1u && edid[16] <= 54u)
        {
            out.manufactureWeek = static_cast<int>(edid[16]);
        }
        int const year = 1990 + static_cast<int>(edid[17]);
        if (year >= 1990 && year <= 2245)
        {
            out.manufactureYear = year;
        }

        // DTD #1 (bytes 54..71): pixel clock != 0 表示有效详细时序描述符
        uint16_t pixelClock = static_cast<uint16_t>(edid[54]) | (static_cast<uint16_t>(edid[55]) << 8);
        if (pixelClock != 0)
        {
            uint32_t hMm = (static_cast<uint32_t>(edid[68] & 0xF0u) << 4) | static_cast<uint32_t>(edid[66]);
            uint32_t vMm = (static_cast<uint32_t>(edid[68] & 0x0Fu) << 8) | static_cast<uint32_t>(edid[67]);
            if (hMm >= 50u && vMm >= 50u && hMm <= 5000u && vMm <= 5000u)
            {
                out.widthMm = static_cast<double>(hMm);
                out.heightMm = static_cast<double>(vMm);
                return out;
            }
        }

        // 回退基本显示参数（cm -> mm）
        if (edid[21] > 0 && edid[22] > 0)
        {
            out.widthMm = static_cast<double>(edid[21]) * 10.0;
            out.heightMm = static_cast<double>(edid[22]) * 10.0;
        }
        return out;
    }

    // 无 EDID / GDI 毫米尺寸时，结合显示器有效 DPI（默认 96）将物理像素边界换算为毫米尺寸
    inline std::pair<double, double> ComputeFallbackSizeMmFromDpi(
        int boundsW,
        int boundsH,
        unsigned int dpiX,
        unsigned int dpiY) noexcept
    {
        double effW = (boundsW > 0) ? static_cast<double>(boundsW) : 1920.0;
        double effH = (boundsH > 0) ? static_cast<double>(boundsH) : 1080.0;
        double effDpiX = (dpiX > 0u) ? static_cast<double>(dpiX) : 96.0;
        double effDpiY = (dpiY > 0u) ? static_cast<double>(dpiY) : 96.0;
        return { (effW / effDpiX) * 25.4, (effH / effDpiY) * 25.4 };
    }

    // 规范化旋转后的物理尺寸（mm）：
    // - 若硬件尺寸无效（<= 0），回退到 bounds / 96.0 * 25.4；
    // - 根据当前桌面逻辑边界（或旋转角度）确保竖屏满足 orientedW <= orientedH，横屏满足 orientedW >= orientedH。
    inline std::pair<double, double> NormalizeOrientedSizeMm(
        double rawWidthMm,
        double rawHeightMm,
        int boundsW,
        int boundsH,
        int rotationDegrees) noexcept
    {
        double w = rawWidthMm;
        double h = rawHeightMm;
        if (!(w > 0.0 && h > 0.0 && std::isfinite(w) && std::isfinite(h)))
        {
            double effW = (boundsW > 0) ? static_cast<double>(boundsW) : 1920.0;
            double effH = (boundsH > 0) ? static_cast<double>(boundsH) : 1080.0;
            w = effW / 96.0 * 25.4;
            h = effH / 96.0 * 25.4;
        }

        bool isPortrait = false;
        if (boundsW > 0 && boundsH > 0 && boundsW != boundsH)
        {
            isPortrait = (boundsH > boundsW);
        }
        else
        {
            int rot = NormalizeRotation(rotationDegrees);
            isPortrait = (rot == 90 || rot == 270);
        }

        if (isPortrait)
        {
            return { std::min(w, h), std::max(w, h) };
        }
        return { std::max(w, h), std::min(w, h) };
    }

    // 规范化旋转后的像素分辨率（width / height）：
    // - 竖屏（boundsH > boundsW，或 bounds 退化且旋转角为 90°/270°）时确保 pixelWidth <= pixelHeight；
    // - 横屏（boundsW > boundsH）时确保 pixelWidth >= pixelHeight；
    // - 非正值原样保留，重复调用幂等（避免二次交换）。
    inline std::pair<int, int> NormalizeOrientedPixelSize(
        int pixelWidth,
        int pixelHeight,
        int boundsW,
        int boundsH,
        int rotationDegrees) noexcept
    {
        bool isPortrait = false;
        if (boundsW > 0 && boundsH > 0 && boundsW != boundsH)
        {
            isPortrait = (boundsH > boundsW);
        }
        else
        {
            int const rot = NormalizeRotation(rotationDegrees);
            isPortrait = (rot == 90 || rot == 270);
        }

        if (pixelWidth > 0 && pixelHeight > 0)
        {
            if (isPortrait && pixelWidth > pixelHeight)
            {
                std::swap(pixelWidth, pixelHeight);
            }
            else if (!isPortrait && boundsW > boundsH && pixelHeight > pixelWidth)
            {
                std::swap(pixelWidth, pixelHeight);
            }
        }
        return { pixelWidth, pixelHeight };
    }

    // 从 Windows PnP monitorDevicePath 提取注册表 Enum\DISPLAY\<HardwareId>\<InstanceId> 两段键名。
    // 例：L"\\\\?\\DISPLAY#DELA1B2#5&1a2b3c&0&UID4352#{e6f07b5f-...}" -> { L"DELA1B2", L"5&1a2b3c&0&UID4352" }
    inline std::optional<std::pair<std::wstring, std::wstring>> ExtractDisplayRegistryPathParts(
        std::wstring_view stableKey)
    {
        static constexpr std::wstring_view kDisplay = L"DISPLAY";
        size_t const n = stableKey.size();
        for (size_t i = 0; i + kDisplay.size() + 2 < n; ++i)
        {
            if (i > 0)
            {
                wchar_t prev = stableKey[i - 1];
                if (prev != L'\\' && prev != L'/' && prev != L'?' && prev != L'#') continue;
            }
            bool matched = true;
            for (size_t k = 0; k < kDisplay.size(); ++k)
            {
                if (Detail::ToAsciiUpper(stableKey[i + k]) != kDisplay[k])
                {
                    matched = false;
                    break;
                }
            }
            if (!matched) continue;

            wchar_t sep1 = stableKey[i + kDisplay.size()];
            if (sep1 != L'#' && sep1 != L'\\') continue;

            size_t hwStart = i + kDisplay.size() + 1;
            size_t hwEnd = hwStart;
            while (hwEnd < n && stableKey[hwEnd] != L'#' && stableKey[hwEnd] != L'\\') ++hwEnd;
            if (hwEnd <= hwStart || hwEnd + 1 >= n) continue;

            size_t instStart = hwEnd + 1;
            size_t instEnd = instStart;
            while (instEnd < n && stableKey[instEnd] != L'#' && stableKey[instEnd] != L'\\') ++instEnd;
            if (instEnd <= instStart) continue;

            return std::make_pair(
                std::wstring(stableKey.substr(hwStart, hwEnd - hwStart)),
                std::wstring(stableKey.substr(instStart, instEnd - instStart)));
        }
        return std::nullopt;
    }

    // 规范化 Windows PnP / WASAPI ContainerID GUID：去空白与大括号、统一小写，过滤全零 GUID。
    inline std::wstring NormalizeContainerId(std::wstring_view raw)
    {
        auto isTrimChar = [](wchar_t ch) noexcept {
            return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == L'\0';
        };
        size_t begin = 0;
        size_t end = raw.size();
        while (begin < end && isTrimChar(raw[begin])) ++begin;
        while (end > begin && isTrimChar(raw[end - 1])) --end;
        if (begin < end && raw[begin] == L'{') ++begin;
        if (end > begin && raw[end - 1] == L'}') --end;
        while (begin < end && isTrimChar(raw[begin])) ++begin;
        while (end > begin && isTrimChar(raw[end - 1])) --end;
        if (begin >= end)
        {
            return {};
        }

        std::wstring out;
        out.reserve(end - begin);
        bool hasNonZeroChar = false;
        for (size_t i = begin; i < end; ++i)
        {
            wchar_t ch = raw[i];
            if (ch >= L'A' && ch <= L'Z')
            {
                ch = static_cast<wchar_t>(ch - L'A' + L'a');
            }
            if (ch != L'0' && ch != L'-')
            {
                hasNonZeroChar = true;
            }
            out.push_back(ch);
        }
        if (!hasNonZeroChar || out == L"00000000-0000-0000-ffff-ffffffffffff")
        {
            return {};
        }
        return out;
    }

    struct DisplayInfo
    {
        std::wstring stableKey;      // EDID monitorDevicePath 或 GDI deviceName 兜底
        std::wstring gdiDeviceName;  // 如 L"\\\\.\\DISPLAY1"
        std::wstring friendlyName;   // 如 L"Redmi G Pro 27U" 或 L"内置显示器"
        bool isBuiltin{ false };
        bool isPrimary{ false };
        bool isSmartMonitor{ true }; // 实机枚举由 SmartMonitorCatalog::IsSupportedSmartMonitor 判定；单测合成结构默认 true
        DisplayTransportFamily transportFamily{ DisplayTransportFamily::Unknown };
        int pixelWidth{ 0 };
        int pixelHeight{ 0 };
        int refreshRateHz{ 0 };
        int rotationDegrees{ 0 };    // 0, 90, 180, 270
        Rect bounds{};
        Rect workArea{};
        std::wstring spatialTag;     // L"左屏" / L"右屏" / L"上屏" / L"下屏" / L"中屏" / L""
        double widthMm{ 0.0 };
        double heightMm{ 0.0 };
        double orientedWidthMm{ 0.0 };
        double orientedHeightMm{ 0.0 };
        uint32_t edidSerialNumber{ 0 };
        int manufactureWeek{ 0 };
        int manufactureYear{ 0 };
        std::wstring containerId;    // 规范化小写 GUID（无大括号，过滤全零与基容器 GUID），供 WASAPI ContainerID 精确绑定
        uint64_t adapterLuid{ 0 };         // CCD path.targetInfo.adapterId 打包 (HighPart<<32 | LowPart)
        uint32_t vidpnTargetId{ 0 };       // CCD path.targetInfo.id（如 4354 vs 4352）
        bool hasVidpnTargetId{ false };    // 区分合法 targetId==0 与无 CCD 元数据兜底
        uint32_t connectorInstance{ 0 };   // CCD DISPLAYCONFIG_TARGET_DEVICE_NAME::connectorInstance
        uint16_t edidManufactureId{ 0 };   // EDID ManufacturerId（与 CCD edidManufactureId 端序一致）
        uint16_t edidProductCodeId{ 0 };   // EDID ProductCodeId（如 0x27B3）

        std::pair<double, double> EffectiveOrientedSizeMm() const noexcept
        {
            if (orientedWidthMm > 0.0 && orientedHeightMm > 0.0)
            {
                return NormalizeOrientedSizeMm(
                    orientedWidthMm, orientedHeightMm, bounds.Width(), bounds.Height(), rotationDegrees);
            }
            return NormalizeOrientedSizeMm(
                widthMm, heightMm, bounds.Width(), bounds.Height(), rotationDegrees);
        }

        bool IsConfigurableSmartMonitor() const noexcept
        {
            return !isBuiltin && isSmartMonitor && !stableKey.empty();
        }

        bool IsExternalDisplay() const noexcept
        {
            return !isBuiltin && !stableKey.empty();
        }

        std::wstring EdidHardwareId() const
        {
            return SmartMonitorCatalog::ExtractEdidHardwareId(stableKey);
        }

        static DisplayInfo FromHardware(
            std::wstring stableKeyVal,
            std::wstring gdiNameVal,
            std::wstring friendlyNameVal,
            bool builtinVal,
            bool primaryVal,
            int widthVal,
            int heightVal,
            int hzVal,
            int rotationVal,
            Rect boundsVal,
            DisplayTransportFamily transportVal = DisplayTransportFamily::Unknown)
        {
            DisplayInfo d;
            d.stableKey = std::move(stableKeyVal);
            d.gdiDeviceName = std::move(gdiNameVal);
            d.friendlyName = std::move(friendlyNameVal);
            d.isBuiltin = builtinVal;
            d.isPrimary = primaryVal;
            d.isSmartMonitor = !builtinVal && SmartMonitorCatalog::IsSupportedSmartMonitor(d.stableKey);
            d.transportFamily = transportVal;
            d.pixelWidth = widthVal;
            d.pixelHeight = heightVal;
            d.refreshRateHz = hzVal;
            d.rotationDegrees = rotationVal;
            d.bounds = boundsVal;
            d.workArea = boundsVal;
            return d;
        }

        bool IsPortrait() const noexcept
        {
            int rot = NormalizeRotation(rotationDegrees);
            if (rot == 90 || rot == 270) return true;
            return !isBuiltin && pixelWidth > 0 && pixelHeight > pixelWidth;
        }

        std::wstring Subtitle() const
        {
            std::wstring out;
            auto appendPart = [&](std::wstring_view part) {
                if (part.empty()) return;
                if (!out.empty()) out += L" \u00B7 "; // " · "
                out.append(part);
            };

            if (isBuiltin)
            {
                appendPart(L"\u5185\u7F6E"); // 内置
            }
            else if (isPrimary)
            {
                appendPart(L"\u4E3B\u5C4F"); // 主屏
            }
            else
            {
                appendPart(L"\u5916\u63A5"); // 外接
            }

            if (IsPortrait())
            {
                appendPart(L"\u7AD6\u5C4F"); // 竖屏
            }

            if (pixelWidth > 0 && pixelHeight > 0)
            {
                std::wstring res = std::to_wstring(pixelWidth) + L"\u00D7" + std::to_wstring(pixelHeight); // ×
                if (refreshRateHz > 0)
                {
                    res += L" @ " + std::to_wstring(refreshRateHz) + L"Hz";
                }
                appendPart(res);
            }
            else if (refreshRateHz > 0)
            {
                appendPart(std::to_wstring(refreshRateHz) + L"Hz");
            }

            return out;
        }

        std::wstring PickerLabel() const
        {
            std::wstring title = friendlyName.empty() ? gdiDeviceName : friendlyName;
            std::wstring sub = Subtitle();
            if (sub.empty()) return title;
            return title + L"\uFF08" + sub + L"\uFF09"; // （...）
        }

        bool operator==(DisplayInfo const& other) const = default;
    };

    // 外接屏幕确定性排序：主屏优先 → 左坐标升序 → 上坐标升序 → stableKey 字典序 → gdiDeviceName 字典序
    inline bool CompareExternalDisplayOrder(DisplayInfo const& lhs, DisplayInfo const& rhs) noexcept
    {
        if (lhs.isPrimary != rhs.isPrimary) return lhs.isPrimary;
        if (lhs.bounds.left != rhs.bounds.left) return lhs.bounds.left < rhs.bounds.left;
        if (lhs.bounds.top != rhs.bounds.top) return lhs.bounds.top < rhs.bounds.top;
        if (lhs.stableKey != rhs.stableKey) return lhs.stableKey < rhs.stableKey;
        return lhs.gdiDeviceName < rhs.gdiDeviceName;
    }

    // 全部物理屏幕展示排序：内置屏优先 → 主屏优先 → 坐标与 stableKey 稳定顺序
    inline bool CompareAllDisplayOrder(DisplayInfo const& lhs, DisplayInfo const& rhs) noexcept
    {
        if (lhs.isBuiltin != rhs.isBuiltin) return lhs.isBuiltin;
        return CompareExternalDisplayOrder(lhs, rhs);
    }

    // 多台外接屏时根据物理屏幕 bounds 中心点与边界跨度计算空间方位标签（左屏/中屏/右屏 或 上屏/中屏/下屏）。
    // 内置屏、单台外接屏或镜像重合屏幕均保持空字符串。
    inline void PopulateSpatialTags(std::vector<DisplayInfo>& displays)
    {
        for (auto& d : displays)
        {
            d.spatialTag.clear();
        }

        std::vector<size_t> peerIndices;
        peerIndices.reserve(displays.size());
        for (size_t i = 0; i < displays.size(); ++i)
        {
            auto const& d = displays[i];
            if (!d.isBuiltin && d.bounds.Width() > 0 && d.bounds.Height() > 0)
            {
                peerIndices.push_back(i);
            }
        }
        if (peerIndices.size() < 2) return;

        double minMidX = displays[peerIndices[0]].bounds.MidX();
        double maxMidX = minMidX;
        double minMidY = displays[peerIndices[0]].bounds.MidY();
        double maxMidY = minMidY;
        int minLeft = displays[peerIndices[0]].bounds.left;
        int maxLeft = minLeft;
        int minTop = displays[peerIndices[0]].bounds.top;
        int maxTop = minTop;

        for (size_t idx : peerIndices)
        {
            auto const& b = displays[idx].bounds;
            minMidX = std::min(minMidX, b.MidX());
            maxMidX = std::max(maxMidX, b.MidX());
            minMidY = std::min(minMidY, b.MidY());
            maxMidY = std::max(maxMidY, b.MidY());
            minLeft = std::min(minLeft, b.left);
            maxLeft = std::max(maxLeft, b.left);
            minTop = std::min(minTop, b.top);
            maxTop = std::max(maxTop, b.top);
        }

        double xSpread = maxMidX - minMidX;
        double ySpread = maxMidY - minMidY;
        double effectiveXSpread = std::max(xSpread, static_cast<double>(maxLeft - minLeft));
        double effectiveYSpread = std::max(ySpread, static_cast<double>(maxTop - minTop));
        if (effectiveXSpread <= 1.0 && effectiveYSpread <= 1.0) return;

        if (xSpread >= ySpread && effectiveXSpread > 1.0)
        {
            std::sort(peerIndices.begin(), peerIndices.end(), [&](size_t a, size_t b) {
                auto const& lhs = displays[a];
                auto const& rhs = displays[b];
                if (std::abs(lhs.bounds.MidX() - rhs.bounds.MidX()) > 1.0)
                    return lhs.bounds.MidX() < rhs.bounds.MidX();
                if (std::abs(lhs.bounds.left - rhs.bounds.left) > 1)
                    return lhs.bounds.left < rhs.bounds.left;
                if (lhs.stableKey != rhs.stableKey)
                    return lhs.stableKey < rhs.stableKey;
                return lhs.gdiDeviceName < rhs.gdiDeviceName;
            });

            displays[peerIndices.front()].spatialTag = L"\u5DE6\u5C4F"; // 左屏
            displays[peerIndices.back()].spatialTag = L"\u53F3\u5C4F";  // 右屏
            if (peerIndices.size() == 3)
            {
                displays[peerIndices[1]].spatialTag = L"\u4E2D\u5C4F"; // 中屏
            }
            return;
        }

        if (effectiveYSpread > 1.0)
        {
            std::sort(peerIndices.begin(), peerIndices.end(), [&](size_t a, size_t b) {
                auto const& lhs = displays[a];
                auto const& rhs = displays[b];
                if (std::abs(lhs.bounds.MidY() - rhs.bounds.MidY()) > 1.0)
                    return lhs.bounds.MidY() < rhs.bounds.MidY();
                if (std::abs(lhs.bounds.top - rhs.bounds.top) > 1)
                    return lhs.bounds.top < rhs.bounds.top;
                if (lhs.stableKey != rhs.stableKey)
                    return lhs.stableKey < rhs.stableKey;
                return lhs.gdiDeviceName < rhs.gdiDeviceName;
            });

            displays[peerIndices.front()].spatialTag = L"\u4E0A\u5C4F"; // 上屏
            displays[peerIndices.back()].spatialTag = L"\u4E0B\u5C4F";  // 下屏
            if (peerIndices.size() == 3)
            {
                displays[peerIndices[1]].spatialTag = L"\u4E2D\u5C4F"; // 中屏
            }
        }
    }

    // 纯逻辑点位命中测试（供单元测试及 Win32 兜底查询）
    inline std::optional<DisplayInfo> FindDisplayAtPoint(
        std::vector<DisplayInfo> const& displays,
        int screenX,
        int screenY)
    {
        for (auto const& d : displays)
        {
            if (d.bounds.Contains(screenX, screenY))
            {
                return d;
            }
        }
        return std::nullopt;
    }

    // 轻量显示器配置条目（与 Config::MonitorProfile 解耦，可独立测试）
    struct MonitorIdentityEntry
    {
        std::string monitorId;
        std::wstring name;
        std::wstring linkedDisplayKey;
        bool isOnline{ true };
        // 用户显式「互换对应」后为 true：方向交叉自愈必须跳过（置于末尾以保持既有位置初始化兼容）
        bool manualDisplayOverride{ false };

        bool operator==(MonitorIdentityEntry const& other) const = default;
    };

    // 三级物理屏幕智能匹配引擎（1:1 对齐 macOS DisplayIdentityMapper）
    class DisplayIdentityMapper
    {
    public:
        struct Mapping
        {
            std::unordered_map<std::wstring, std::string> monitorIdByDisplayKey;
            std::unordered_map<std::string, std::wstring> displayKeyByMonitorId;

            bool operator==(Mapping const& other) const = default;
        };

        // 从自定义名称中提取唯一明确的刷新率数字（如 L"Redmi G Pro 27U 160Hz" -> 160）。
        // 不区分大小写；若不含刷新率或出现多个不同刷新率，返回 nullopt。
        static std::optional<int> ExtractRefreshRateHz(std::wstring_view name)
        {
            std::set<int> detected;
            size_t const n = name.size();
            size_t i = 0;
            while (i < n)
            {
                if (name[i] < L'0' || name[i] > L'9')
                {
                    ++i;
                    continue;
                }
                size_t start = i;
                while (i < n && name[i] >= L'0' && name[i] <= L'9') ++i;
                size_t len = i - start;
                if (len < 2 || len > 3) continue;

                // 跳过可选空白
                size_t j = i;
                while (j < n && (name[j] == L' ' || name[j] == L'\t')) ++j;
                if (j + 1 >= n) continue;

                wchar_t h = name[j];
                wchar_t z = name[j + 1];
                if ((h != L'h' && h != L'H') || (z != L'z' && z != L'Z')) continue;

                // Hz 后不可紧跟字母或数字
                if (j + 2 < n && Detail::IsAsciiAlphaNum(name[j + 2])) continue;

                int hz = 0;
                for (size_t k = start; k < i; ++k)
                {
                    hz = hz * 10 + static_cast<int>(name[k] - L'0');
                }
                if (hz >= 24 && hz <= 1000)
                {
                    detected.insert(hz);
                }
            }
            if (detected.size() != 1) return std::nullopt;
            return *detected.begin();
        }

        // 自定义名称中的屏幕方向提示（如 L"竖屏" / L"横屏" / L"Portrait" / L"Landscape"）
        enum class OrientationHint
        {
            None = 0,
            Portrait = 1,
            Landscape = 2,
        };

        // 从自定义名称中提取唯一明确的方向提示；同时含竖/横关键字（如 L"横竖屏"）或均不含时返回 None。
        // 中文关键字使用 \u 转义，规避源码页差异：竖=\u7AD6 横=\u6A2A 屏=\u5C4F 向=\u5411 纵=\u7EB5。
        static OrientationHint ExtractOrientationHint(std::wstring_view name)
        {
            auto trimmed = Detail::TrimWide(name);
            std::wstring lowered;
            lowered.reserve(trimmed.size());
            for (wchar_t ch : trimmed)
            {
                lowered.push_back((ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch);
            }

            auto contains = [&](std::wstring_view needle) {
                return lowered.find(needle) != std::wstring::npos;
            };

            // 单字「竖」/「横」仅在整个名称恰为该字时才算提示，避免误伤 L"横店" / L"纵横" 等无关词。
            bool const hasPortrait = lowered == L"\u7AD6"
                || contains(L"\u7AD6\u5C4F") || contains(L"\u7AD6\u5411")
                || contains(L"\u7EB5\u5411") || contains(L"\u7AD6\u653E")
                || contains(L"portrait") || contains(L"vertical");
            bool const hasLandscape = lowered == L"\u6A2A"
                || contains(L"\u6A2A\u5C4F") || contains(L"\u6A2A\u5411")
                || contains(L"\u6A2A\u653E")
                || contains(L"landscape") || contains(L"horizontal");

            if (hasPortrait == hasLandscape) return OrientationHint::None;
            return hasPortrait ? OrientationHint::Portrait : OrientationHint::Landscape;
        }

        // 三级智能匹配（零误绑版）：
        // 0. 硬门禁：仅允许 `!isBuiltin && isSmartMonitor && !stableKey.empty()` 的智能外接屏参与映射；
        //    内置屏与普通外接屏（如 XMI27B2）绝不会被绑定到任何显示器配置；
        // 1. 显式 linkedDisplayKey 精确命中在线智能外接屏；
        //    若 linkedDisplayKey 非空但未命中当前在线智能屏，说明该显示器已从本机物理断开，绝不盲目回退劫持其他屏幕！
        //    之后对相互颠倒的竖/横屏名称配置做方向交叉绑定自愈；
        // 2. 仅针对未显式绑定配置（linkedDisplayKey 为空），先按名称竖/横方向提示、再按名称唯一刷新率配对未占用智能外接屏；
        // 3. 仅针对剩余未显式绑定配置，按确定性顺序一对一分配给剩余智能外接屏。
        static Mapping Resolve(
            std::vector<DisplayInfo> const& displays,
            std::vector<MonitorIdentityEntry> const& monitors)
        {
            std::vector<DisplayInfo const*> externalDisplays;
            externalDisplays.reserve(displays.size());
            std::unordered_set<std::wstring> externalKeySet;
            for (auto const& d : displays)
            {
                if (d.IsConfigurableSmartMonitor())
                {
                    if (externalKeySet.insert(d.stableKey).second)
                    {
                        externalDisplays.push_back(&d);
                    }
                }
            }

            Mapping mapping;
            std::unordered_set<std::wstring> claimedDisplayKeys;
            std::unordered_set<std::string> claimedMonitorIds;

            auto bind = [&](std::wstring const& displayKey, std::string const& monitorId) {
                mapping.monitorIdByDisplayKey[displayKey] = monitorId;
                mapping.displayKeyByMonitorId[monitorId] = displayKey;
                claimedDisplayKeys.insert(displayKey);
                claimedMonitorIds.insert(monitorId);
            };

            // 第一优先级：显式 linkedDisplayKey 精确命中在线智能外接屏幕
            for (auto const& m : monitors)
            {
                if (m.monitorId.empty() || m.linkedDisplayKey.empty()) continue;
                if (claimedMonitorIds.contains(m.monitorId)) continue;
                if (claimedDisplayKeys.contains(m.linkedDisplayKey)) continue;
                if (!externalKeySet.contains(m.linkedDisplayKey)) continue;
                bind(m.linkedDisplayKey, m.monitorId);
            }

            // 第一优先级之后：方向交叉绑定自愈。
            // 两块 EDID 完全相同的显示器，其 linkedDisplayKey 可能在换线后互相颠倒（名称为 L"竖屏" 的配置绑到了横屏，反之亦然）。
            // 仅当一对配置名称方向提示相反、且各自当前绑定屏幕方向均与其提示相反、而互换后恰好都吻合时才互换，绝不触碰其他情形。
            {
                std::vector<MonitorIdentityEntry const*> boundList;
                for (auto const& m : monitors)
                {
                    if (m.monitorId.empty()) continue;
                    if (m.manualDisplayOverride) continue;
                    if (!mapping.displayKeyByMonitorId.contains(m.monitorId)) continue;
                    boundList.push_back(&m);
                }

                auto findDisplay = [&](std::wstring const& key) -> DisplayInfo const* {
                    for (auto const* d : externalDisplays)
                    {
                        if (d->stableKey == key) return d;
                    }
                    return nullptr;
                };

                std::vector<bool> healed(boundList.size(), false);
                for (size_t i = 0; i < boundList.size(); ++i)
                {
                    if (healed[i]) continue;
                    for (size_t j = i + 1; j < boundList.size(); ++j)
                    {
                        if (healed[i]) break;
                        if (healed[j]) continue;

                        auto const* mA = boundList[i];
                        auto const* mB = boundList[j];
                        auto const* dA = findDisplay(mapping.displayKeyByMonitorId.at(mA->monitorId));
                        auto const* dB = findDisplay(mapping.displayKeyByMonitorId.at(mB->monitorId));
                        if (dA == nullptr || dB == nullptr) continue;
                        if (!(dA->pixelWidth > 0 && dA->pixelHeight > 0 && dB->pixelWidth > 0 && dB->pixelHeight > 0)) continue;

                        auto const hintA = ExtractOrientationHint(mA->name);
                        auto const hintB = ExtractOrientationHint(mB->name);
                        if (hintA == OrientationHint::None || hintB == OrientationHint::None || hintA == hintB) continue;

                        bool const aWantsPortrait = (hintA == OrientationHint::Portrait);
                        bool const bWantsPortrait = (hintB == OrientationHint::Portrait);
                        if (dA->IsPortrait() != aWantsPortrait && dB->IsPortrait() != bWantsPortrait
                            && dB->IsPortrait() == aWantsPortrait && dA->IsPortrait() == bWantsPortrait)
                        {
                            std::wstring const keyA = dA->stableKey;
                            std::wstring const keyB = dB->stableKey;
                            mapping.displayKeyByMonitorId[mA->monitorId] = keyB;
                            mapping.displayKeyByMonitorId[mB->monitorId] = keyA;
                            mapping.monitorIdByDisplayKey[keyB] = mA->monitorId;
                            mapping.monitorIdByDisplayKey[keyA] = mB->monitorId;
                            healed[i] = true;
                            healed[j] = true;
                        }
                    }
                }
            }

            // 仅收集未显式绑定配置（linkedDisplayKey 为空）。
            // 显式绑定到其他屏幕（当前已物理断开或指向非智能/内置屏）的配置绝不盲目回退劫持本机其他屏幕。
            std::vector<MonitorIdentityEntry const*> unlinkedMonitors;
            for (auto const& m : monitors)
            {
                if (m.monitorId.empty() || claimedMonitorIds.contains(m.monitorId)) continue;
                if (m.linkedDisplayKey.empty())
                {
                    unlinkedMonitors.push_back(&m);
                }
            }

            auto runHzMatching = [&](std::vector<MonitorIdentityEntry const*> const& candidates) {
                std::unordered_map<int, size_t> monitorCountByHz;
                for (auto const* m : candidates)
                {
                    if (claimedMonitorIds.contains(m->monitorId)) continue;
                    if (auto hz = ExtractRefreshRateHz(m->name))
                    {
                        ++monitorCountByHz[*hz];
                    }
                }

                for (auto const* m : candidates)
                {
                    if (claimedMonitorIds.contains(m->monitorId)) continue;
                    auto hz = ExtractRefreshRateHz(m->name);
                    if (!hz || monitorCountByHz[*hz] != 1) continue;

                    DisplayInfo const* matchedDisplay = nullptr;
                    size_t matchCount = 0;
                    for (auto const* d : externalDisplays)
                    {
                        if (claimedDisplayKeys.contains(d->stableKey)) continue;
                        if (d->refreshRateHz == *hz)
                        {
                            matchedDisplay = d;
                            ++matchCount;
                        }
                    }
                    if (matchCount == 1 && matchedDisplay != nullptr)
                    {
                        bind(matchedDisplay->stableKey, m->monitorId);
                    }
                }
            };

            // 方向优先：名称含竖/横提示的未绑定配置，按屏幕实际方向无歧义地一对一（N 对 N）配对，
            // 避免“主屏优先”的顺序兜底把 L"竖屏" 误配到横屏（EDID 完全相同的双屏场景）。
            auto runOrientationMatching = [&](std::vector<MonitorIdentityEntry const*> const& candidates) {
                for (OrientationHint targetHint : { OrientationHint::Portrait, OrientationHint::Landscape })
                {
                    bool const wantPortrait = (targetHint == OrientationHint::Portrait);

                    std::vector<MonitorIdentityEntry const*> matchingMonitors;
                    for (auto const* m : candidates)
                    {
                        if (claimedMonitorIds.contains(m->monitorId)) continue;
                        if (ExtractOrientationHint(m->name) == targetHint) matchingMonitors.push_back(m);
                    }

                    std::vector<DisplayInfo const*> matchingDisplays;
                    for (auto const* d : externalDisplays)
                    {
                        if (claimedDisplayKeys.contains(d->stableKey)) continue;
                        if (d->pixelWidth > 0 && d->pixelHeight > 0 && d->IsPortrait() == wantPortrait)
                        {
                            matchingDisplays.push_back(d);
                        }
                    }
                    std::sort(matchingDisplays.begin(), matchingDisplays.end(), [](DisplayInfo const* a, DisplayInfo const* b) {
                        return CompareExternalDisplayOrder(*a, *b);
                    });

                    if (!matchingMonitors.empty() && matchingMonitors.size() == matchingDisplays.size())
                    {
                        for (size_t k = 0; k < matchingMonitors.size(); ++k)
                        {
                            bind(matchingDisplays[k]->stableKey, matchingMonitors[k]->monitorId);
                        }
                    }
                }
            };

            runOrientationMatching(unlinkedMonitors);

            // 第二优先级：名称刷新率智能配对（仅未绑定配置）
            runHzMatching(unlinkedMonitors);

            // 第三优先级：确定性顺序一对一分配剩余智能外接屏幕（仅未绑定配置）
            std::vector<DisplayInfo const*> remainingDisplays;
            for (auto const* d : externalDisplays)
            {
                if (!claimedDisplayKeys.contains(d->stableKey))
                {
                    remainingDisplays.push_back(d);
                }
            }
            std::sort(remainingDisplays.begin(), remainingDisplays.end(), [](DisplayInfo const* a, DisplayInfo const* b) {
                return CompareExternalDisplayOrder(*a, *b);
            });

            std::vector<MonitorIdentityEntry const*> remainingMonitors;
            for (auto const* m : unlinkedMonitors)
            {
                if (!claimedMonitorIds.contains(m->monitorId))
                {
                    remainingMonitors.push_back(m);
                }
            }

            size_t const pairCount = std::min(remainingDisplays.size(), remainingMonitors.size());
            for (size_t i = 0; i < pairCount; ++i)
            {
                bind(remainingDisplays[i]->stableKey, remainingMonitors[i]->monitorId);
            }

            return mapping;
        }

        // 解析面向用户的屏幕显示标题：命中非空自定义名称优先展示自定义名称，否则回退系统名称
        static std::wstring ResolvedDisplayTitle(
            DisplayInfo const& display,
            std::vector<MonitorIdentityEntry> const& monitors,
            Mapping const& mapping)
        {
            std::wstring fallback = display.friendlyName.empty() ? display.gdiDeviceName : display.friendlyName;
            if (!display.IsConfigurableSmartMonitor()) return fallback;

            auto it = mapping.monitorIdByDisplayKey.find(display.stableKey);
            if (it == mapping.monitorIdByDisplayKey.end()) return fallback;

            for (auto const& m : monitors)
            {
                if (m.monitorId == it->second)
                {
                    auto trimmed = Detail::TrimWide(m.name);
                    return trimmed.empty() ? fallback : std::wstring(trimmed);
                }
            }
            return fallback;
        }

        // 计算两台已映射智能外接屏互换后的显式 linkedDisplayKey 字典 [monitorId -> newDisplayKey]
        static std::optional<std::unordered_map<std::string, std::wstring>> SwapBindings(
            std::vector<DisplayInfo> const& displays,
            std::vector<MonitorIdentityEntry> const& monitors)
        {
            std::vector<DisplayInfo const*> externalDisplays;
            for (auto const& d : displays)
            {
                if (d.IsConfigurableSmartMonitor())
                {
                    externalDisplays.push_back(&d);
                }
            }
            if (externalDisplays.size() < 2 || monitors.size() < 2)
            {
                return std::nullopt;
            }

            Mapping mapping = Resolve(displays, monitors);
            std::vector<std::pair<std::string, std::wstring>> mappedPairs;
            for (auto const& m : monitors)
            {
                auto it = mapping.displayKeyByMonitorId.find(m.monitorId);
                if (it != mapping.displayKeyByMonitorId.end())
                {
                    mappedPairs.emplace_back(m.monitorId, it->second);
                }
            }

            if (mappedPairs.size() == 2)
            {
                auto const& first = mappedPairs[0];
                auto const& second = mappedPairs[1];
                if (first.first == second.first || first.second == second.second)
                {
                    return std::nullopt;
                }
                std::unordered_map<std::string, std::wstring> swapped;
                swapped[first.first] = second.second;
                swapped[second.first] = first.second;
                return swapped;
            }

            return std::nullopt;
        }

        static bool CanSwapBindings(
            std::vector<DisplayInfo> const& displays,
            std::vector<MonitorIdentityEntry> const& monitors)
        {
            return SwapBindings(displays, monitors).has_value();
        }

        // 根据鼠标所在屏幕 stableKey 决定快捷键目标显示器 ID（内置屏、普通非智能外接屏或目标离线返回 nullopt）
        static std::optional<std::string> ResolveMonitorAtDisplay(
            std::wstring const& displayKey,
            std::vector<DisplayInfo> const& displays,
            std::vector<MonitorIdentityEntry> const& monitors)
        {
            for (auto const& d : displays)
            {
                if (d.stableKey == displayKey && !d.IsConfigurableSmartMonitor())
                {
                    return std::nullopt;
                }
            }

            Mapping mapping = Resolve(displays, monitors);
            auto it = mapping.monitorIdByDisplayKey.find(displayKey);
            if (it == mapping.monitorIdByDisplayKey.end())
            {
                return std::nullopt;
            }

            for (auto const& m : monitors)
            {
                if (m.monitorId == it->second)
                {
                    return m.isOnline ? std::optional<std::string>(m.monitorId) : std::nullopt;
                }
            }
            return std::nullopt;
        }
    };

    // 三级控制后端纯逻辑判定：内置屏 -> None，白名单智能屏 -> Smart，外接屏按 DDC 能力与强制开关分流至 Ddc / SoftwareGamma
    inline DisplayBackendKind ClassifyDisplayBackend(
        DisplayInfo const& display,
        bool ddcSupported,
        bool forceSoftwareGamma = false) noexcept
    {
        if (display.isBuiltin || display.stableKey.empty())
        {
            return DisplayBackendKind::None;
        }
        if (display.IsConfigurableSmartMonitor())
        {
            return DisplayBackendKind::Smart;
        }
        if (!forceSoftwareGamma && ddcSupported)
        {
            return DisplayBackendKind::Ddc;
        }
        return DisplayBackendKind::SoftwareGamma;
    }

    // 五级显示控制能力分层判定（Tier 0 ~ Tier 4）
    inline DisplayControlTier ClassifyDisplayControlTier(
        DisplayInfo const& display,
        DisplayControlCapabilities const& caps) noexcept
    {
        bool const needAlphaOverlay = caps.forceAlphaOverlay
            || caps.advancedColorEnabled
            || caps.gammaRampFailed
            || caps.isDisplayLinkOrVirtual;

        if (display.isBuiltin)
        {
            if (!caps.forceSoftwareDimming && !caps.forceAlphaOverlay && caps.wmiBrightnessAvailable)
            {
                return DisplayControlTier::Tier0BuiltinWmi;
            }
            return needAlphaOverlay
                ? DisplayControlTier::Tier4AlphaOverlay
                : DisplayControlTier::Tier3SoftwareGamma;
        }

        if (display.IsConfigurableSmartMonitor())
        {
            return DisplayControlTier::Tier1Smart;
        }

        if (!caps.forceSoftwareDimming
            && !caps.forceAlphaOverlay
            && !caps.isDisplayLinkOrVirtual
            && caps.ddcSupported)
        {
            return DisplayControlTier::Tier2Ddc;
        }

        return needAlphaOverlay
            ? DisplayControlTier::Tier4AlphaOverlay
            : DisplayControlTier::Tier3SoftwareGamma;
    }

    // 将五级能力模型向下兼容映射至既有 DisplayBackendKind
    inline constexpr DisplayBackendKind ToLegacyDisplayBackend(DisplayControlTier tier) noexcept
    {
        switch (tier)
        {
        case DisplayControlTier::Tier0BuiltinWmi:
            return DisplayBackendKind::None;
        case DisplayControlTier::Tier1Smart:
            return DisplayBackendKind::Smart;
        case DisplayControlTier::Tier2Ddc:
            return DisplayBackendKind::Ddc;
        case DisplayControlTier::Tier3SoftwareGamma:
        case DisplayControlTier::Tier4AlphaOverlay:
        default:
            return DisplayBackendKind::SoftwareGamma;
        }
    }

    // 判断 stableKey 是否属于无 EDID PnP 路径的 GDI 设备名兜底键（例如 CCD 软重连/唤醒窗口期瞬态返回的 \\.\DISPLAYx）。
    inline bool IsGdiFallbackDisplayKey(
        std::wstring_view stableKey,
        std::wstring_view gdiDeviceName = {})
    {
        if (stableKey.empty())
        {
            return false;
        }
        if (!SmartMonitorCatalog::ExtractEdidHardwareId(stableKey).empty())
        {
            return false;
        }
        if (!gdiDeviceName.empty() && Detail::EqualsAsciiIgnoreCase(stableKey, gdiDeviceName))
        {
            return true;
        }
        static constexpr std::wstring_view kGdiDisplayPrefix = L"\\\\.\\DISPLAY";
        return Detail::StartsWithAsciiIgnoreCase(stableKey, kGdiDisplayPrefix);
    }

    // 决定是否抑制将某块物理屏幕合成为通用外接屏条目（Tier 2 DDC / Tier 3 SoftwareGamma）：
    // - 非外接屏或已识别的智能显示器本身不进入通用外接屏合成；
    // - 当存在未匹配到物理屏的已配置智能显示器，或刚执行完 CCD 软重连处于拓扑稳定宽限期时，
    //   抑制无 EDID 的 GDI 兜底键（\\.\DISPLAYx）合成，避免将唤醒中的智能显示器误判为幽灵通用屏并触发无效 DDC 探测；
    // - 具备真实 EDID PnP 路径的通用外接屏（如 \\?\DISPLAY#DELA1B2#...）永不抑制；
    //   无未匹配智能屏且不在软重连宽限期时，GDI 兜底屏仍允许正常合成。
    inline bool ShouldSuppressSyntheticExternalDisplay(
        DisplayInfo const& display,
        bool hasUnmatchedConfiguredSmartMonitor,
        bool withinSoftReconnectSettlingWindow)
    {
        if (!display.IsExternalDisplay() || display.IsConfigurableSmartMonitor())
        {
            return true;
        }
        if (IsGdiFallbackDisplayKey(display.stableKey, display.gdiDeviceName)
            && (hasUnmatchedConfiguredSmartMonitor || withinSoftReconnectSettlingWindow))
        {
            return true;
        }
        return false;
    }

    // GDI 256 级 3 通道 Gamma LUT 原始数据结构（与 Win32 WORD[3][256] 内存布局 1:1 一致）
    using GammaRampData = std::array<std::array<uint16_t, 256>, 3>;

    // 标准线性单位 Gamma LUT（0..65535 均匀分布）
    inline GammaRampData BuildIdentityGammaRamp() noexcept
    {
        GammaRampData ramp{};
        for (size_t i = 0; i < 256; ++i)
        {
            uint16_t val = static_cast<uint16_t>(i * 257u);
            ramp[0][i] = val;
            ramp[1][i] = val;
            ramp[2][i] = val;
        }
        return ramp;
    }

    // SoftwareGamma 0..100 亮度曲线缩放因子：
    // - 100% 精确返回 1.0（原样还原基线 ICC/OS 曲线，零色偏）；
    // - 0% 保留 0.15 安全最低可见亮度（与 3 秒长按软熄屏纯黑消隐分离，防止误拖至 0% 看不清恢复）。
    inline double SoftwareGammaScaleFactor(int brightnessPercent) noexcept
    {
        int clamped = std::clamp(brightnessPercent, 0, 100);
        if (clamped >= 100) return 1.0;
        constexpr double kMinVisibleFactor = 0.15;
        double normalized = static_cast<double>(clamped) / 100.0;
        // 轻微感知平滑曲线（gamma ~ 1.15），兼顾低亮度微调手感与单调递增
        double curved = std::pow(normalized, 1.15);
        return kMinVisibleFactor + (1.0 - kMinVisibleFactor) * curved;
    }

    // 基于已捕获的系统基线 Gamma LUT 生成目标亮度（或纯黑软熄屏）Gamma 曲线。
    // brightnessPercent == 100 && !blanked 时精确逐元素返回 baseline。
    inline GammaRampData ScaleGammaRamp(
        GammaRampData const& baseline,
        int brightnessPercent,
        bool blanked) noexcept
    {
        if (blanked)
        {
            return GammaRampData{};
        }
        int clamped = std::clamp(brightnessPercent, 0, 100);
        if (clamped >= 100)
        {
            return baseline;
        }

        double const factor = SoftwareGammaScaleFactor(clamped);
        GammaRampData scaled{};
        for (size_t c = 0; c < 3; ++c)
        {
            for (size_t i = 0; i < 256; ++i)
            {
                long v = std::lround(static_cast<double>(baseline[c][i]) * factor);
                scaled[c][i] = static_cast<uint16_t>(std::clamp<long>(v, 0L, 65535L));
            }
        }
        return scaled;
    }

    // Tier 3 Gamma LUT 基线诊断（检测异常黑屏基线、线性偏离与 Windows Night Light 暖色温滤镜污染）
    struct GammaBaselineAnalysis
    {
        bool isValid{ false };
        bool isNearLinear{ false };
        bool likelyNightLightOrColorTinted{ false };
        uint16_t maxDeviationFromIdentity{ 0 };
        int32_t redMinusBlueEndpointDelta{ 0 };

        bool operator==(GammaBaselineAnalysis const&) const = default;
    };

    inline GammaBaselineAnalysis AnalyzeGammaBaseline(GammaRampData const& ramp) noexcept
    {
        GammaBaselineAnalysis out{};
        uint16_t const maxEnd = std::max({ ramp[0][255], ramp[1][255], ramp[2][255] });
        if (maxEnd < 8192u)
        {
            // 全黑或极端压暗的异常基线（例如上次崩溃残留的熄屏 LUT），绝不可作为安全基线
            out.isValid = false;
            out.isNearLinear = false;
            out.maxDeviationFromIdentity = static_cast<uint16_t>(65535u - maxEnd);
            out.redMinusBlueEndpointDelta =
                static_cast<int32_t>(ramp[0][255]) - static_cast<int32_t>(ramp[2][255]);
            return out;
        }

        out.isValid = true;
        uint32_t maxDev = 0;
        for (size_t c = 0; c < 3; ++c)
        {
            for (size_t i = 0; i < 256; ++i)
            {
                uint32_t const identityVal = static_cast<uint32_t>(i * 257u);
                uint32_t const actualVal = static_cast<uint32_t>(ramp[c][i]);
                uint32_t const dev = (actualVal >= identityVal)
                    ? (actualVal - identityVal)
                    : (identityVal - actualVal);
                if (dev > maxDev) maxDev = dev;
            }
        }

        out.maxDeviationFromIdentity = static_cast<uint16_t>(std::min<uint32_t>(maxDev, 65535u));
        out.redMinusBlueEndpointDelta =
            static_cast<int32_t>(ramp[0][255]) - static_cast<int32_t>(ramp[2][255]);

        // 常规温和 ICC 校色偏离通常在 2048 以内；Windows Night Light 会显著压低蓝通道（R[255] - B[255] >= 4096）
        constexpr uint32_t kNearLinearThreshold = 2048u;
        constexpr int32_t kNightLightEndpointDeltaThreshold = 4096;
        constexpr uint32_t kHeavyNonLinearDeviationThreshold = 6144u;

        out.isNearLinear = (maxDev <= kNearLinearThreshold);
        out.likelyNightLightOrColorTinted =
            (out.redMinusBlueEndpointDelta >= kNightLightEndpointDeltaThreshold)
            || (maxDev >= kHeavyNonLinearDeviationThreshold);
        return out;
    }

    // 根据首次捕获的 Gamma LUT 选择供 SoftwareGamma 缩放的安全基线：
    // - 无效/全黑基线或检测到 Night Light 显著色温偏移时回退线性单位 LUT，避免叠乘污染；
    // - 线性或温和 ICC 校色曲线则原样保留。
    inline GammaRampData SelectSafeGammaBaseline(
        GammaRampData const& captured,
        GammaBaselineAnalysis* outAnalysis = nullptr) noexcept
    {
        GammaBaselineAnalysis const analysis = AnalyzeGammaBaseline(captured);
        if (outAnalysis) *outAnalysis = analysis;
        if (!analysis.isValid || analysis.likelyNightLightOrColorTinted)
        {
            return BuildIdentityGammaRamp();
        }
        return captured;
    }

    // 检测指定屏幕是否处于 HDR（Advanced Color）模式（Win32 查询 DisplayConfigGetDeviceInfo）
    bool IsDisplayAdvancedColorEnabled(std::wstring const& gdiDeviceName) noexcept;

    // 平台实现接口（Windows 使用 QueryDisplayConfig + EnumDisplayMonitors，非 Windows 提供安全空桩）
    std::vector<DisplayInfo> EnumerateActiveDisplays();
    std::optional<DisplayInfo> DisplayAtPoint(int screenX, int screenY);
    std::optional<DisplayInfo> DisplayAtCursor();

    // 非活动但物理在线显示器条目（独立于 EnumerateActiveDisplays，供孤儿非活动物理屏探测与定向激活）
    struct InactiveAvailableDisplay
    {
        std::wstring stableKey; // monitorDevicePath（如 \\?\DISPLAY#XMI27B3#...#UID4352#...）
        std::wstring friendlyName;
        bool isBuiltin{ false };
        bool isSmartMonitor{ false };
        DisplayTransportFamily transportFamily{ DisplayTransportFamily::Unknown };
        bool activeInDatabase{ false }; // QDC_DATABASE_CURRENT 中是否存在对应活跃路径
        uint32_t edidSerialNumber{ 0 };
        int manufactureWeek{ 0 };
        int manufactureYear{ 0 };
        double widthMm{ 0.0 };
        double heightMm{ 0.0 };
        std::wstring containerId; // 规范化小写 GUID（无大括号，过滤全零与基容器 GUID）
        uint64_t adapterLuid{ 0 };
        uint32_t vidpnTargetId{ 0 };
        bool hasVidpnTargetId{ false };
        uint32_t connectorInstance{ 0 };
        uint16_t edidManufactureId{ 0 };
        uint16_t edidProductCodeId{ 0 };
        bool operator==(InactiveAvailableDisplay const&) const = default;
    };

    std::vector<InactiveAvailableDisplay> QueryInactiveAvailableDisplays(
        bool* outQuerySucceeded = nullptr,
        int32_t* outLastStatus = nullptr);

    // 三态物理可用性探测结果（区分物理在线、明确不可用与 CCD 查询受阻如锁屏/UAC ERROR_ACCESS_DENIED）
    enum class TargetAvailabilityState : int
    {
        Available = 0,    // QDC_ALL_PATHS 成功且命中 targetAvailable != FALSE
        Unavailable = 1,  // QDC_ALL_PATHS 成功且明确未命中 / targetAvailable == FALSE
        QueryFailed = 2,  // QueryDisplayConfig 返回错误（如 ERROR_ACCESS_DENIED = 5）
    };

    struct TargetAvailabilityProbe
    {
        TargetAvailabilityState state{ TargetAvailabilityState::QueryFailed };
        int32_t lastStatus{ 0 }; // Win32 LONG 错误码（ERROR_SUCCESS = 0）
        bool operator==(TargetAvailabilityProbe const&) const = default;
    };

    struct DisplayOriginUpdate
    {
        std::wstring gdiDeviceName;
        int osX{ 0 };
        int osY{ 0 };
    };

    // 使用 Win32 ChangeDisplaySettingsExW (CDS_NORESET [+ CDS_UPDATEREGISTRY] + 最终原子提交) 批量写入本机多屏坐标。
    // saveToDatabase == false 时仅会话生效（仅 CDS_NORESET，绝不写注册表 / 系统多屏数据库）；缺省 true 保持历史行为。
    bool ApplyDisplayOrigins(std::vector<DisplayOriginUpdate> const& updates, bool saveToDatabase = true);

    // 将指定活跃显示器旋转到 rotationDegrees（0/90/180/270，其余值就近归一化）。
    // 优先走 CCD（按 stableKey 规范化匹配活跃路径，回退 gdiDeviceName）：已是目标旋转直接返回 true；
    // 朝向奇偶翻转时同步交换 sourceMode 宽高。saveToDatabase == false 时严禁附加 SDC_SAVE_TO_DATABASE。
    // CCD 失败再回退 ChangeDisplaySettingsExW（saveToDatabase ? CDS_UPDATEREGISTRY : 0）。
    // 非 Win32 平台为桩实现：返回 true，并更新已知旋转缓存，便于可移植测试。
    bool ApplyDisplayRotation(
        std::wstring const& gdiDeviceName,
        std::wstring const& stableKey,
        int rotationDegrees,
        bool saveToDatabase = false);

    // 桌面显示模式选项（Windows：像素分辨率 + 可用刷新率；hidpi 恒为 false —— 绝不触碰每显示器 DPI 缩放）。
    // id 为确定性打包：((w & 0x7FFF) << 16) | ((h & 0x7FFF) << 1) | (hidpi ? 1 : 0)。
    struct DisplayModeOption
    {
        uint32_t id{ 0 };
        uint32_t w{ 0 };
        uint32_t h{ 0 };
        uint32_t pxW{ 0 };
        uint32_t pxH{ 0 };
        bool hidpi{ false };
        std::vector<uint16_t> rates;   // 降序、去重
        bool active{ false };

        bool operator==(DisplayModeOption const&) const = default;
    };

    // 枚举指定 GDI 设备的精选桌面模式（跳过隔行与 < 32bpp；至多 24 个分辨率 × 16 个刷新率，始终含当前活动模式）。
    // 非 Win32 平台返回空（桩）。
    std::vector<DisplayModeOption> EnumerateDisplayModes(std::wstring const& gdiDeviceName);

    // 一次性应用旋转 + 像素分辨率 + 刷新率（目标 (pixelWidth, pixelHeight) 自动按 targetRotationDegrees 奇偶转置；
    // 最佳模式由纯函数 DisplayConvergence::SelectBestWindowsDisplayMode 选择：精确 (W,H,Hz) → 同分辨率最高 Hz → 原生最大面积 + 最高 Hz）。
    // 绝不修改每显示器 Windows DPI 缩放；saveToDatabase == true 时附加 CDS_UPDATEREGISTRY。
    // 成功后更新已知旋转缓存并修补软断开账本基线（宽高 / 旋转 / 刷新率）。
    // 非 Win32 平台为桩：记录归一化旋转并返回 true。
    bool ApplyDisplayModeAndRotation(
        std::wstring const& gdiDeviceName,
        std::wstring const& stableKey,
        int targetRotationDegrees,
        int targetPixelWidth,
        int targetPixelHeight,
        int targetRefreshRateHz,
        bool saveToDatabase);

    // 使用 Win32 CCD (QueryDisplayConfig + SetDisplayConfig) 仅修改源模式原点，避免 ChangeDisplaySettingsExW 长黑屏；
    // saveToDatabase == false 时仅会话生效，true 时附加 SDC_SAVE_TO_DATABASE；CCD 失败时自动回退 ApplyDisplayOrigins。
    bool ApplyDisplayOriginsCcd(std::vector<DisplayOriginUpdate> const& updates, bool saveToDatabase);

    // Gamma 纯黑消隐、连续 SoftwareGamma 调光（0..100）与可靠基线还原器
    class GammaBlanker
    {
    public:
        static GammaBlanker& Instance() noexcept;
        // 零锁、零堆分配紧急恢复接口（供 Crash.cpp / TrayHost 崩溃钩子安全还原所有已修改屏幕的 Gamma 基线）
        static bool HasModifiedGammaAtomic() noexcept;
        static void EmergencyRestoreAllAtomic() noexcept;

        bool Blank(std::wstring const& gdiDeviceName);
        bool SetBrightness(std::wstring const& gdiDeviceName, int brightnessPercent);
        int CurrentBrightness(std::wstring const& gdiDeviceName) const;
        bool Restore(std::wstring const& gdiDeviceName);
        void RestoreAll();
        bool IsBlanked(std::wstring const& gdiDeviceName) const;
        bool IsModified(std::wstring const& gdiDeviceName) const;
        bool HasNonLinearBaseline(std::wstring const& gdiDeviceName) const;
        bool LastWriteFailed(std::wstring const& gdiDeviceName) const;

        // 便捷别名
        bool BlankDisplay(std::wstring const& gdiDeviceName) { return Blank(gdiDeviceName); }
        bool RestoreDisplay(std::wstring const& gdiDeviceName) { return Restore(gdiDeviceName); }

    private:
        GammaBlanker() = default;
        ~GammaBlanker();
        GammaBlanker(GammaBlanker const&) = delete;
        GammaBlanker& operator=(GammaBlanker const&) = delete;
    };

    // Win32 CCD 软断开/重连轻量诊断结构（无 Win32 类型泄漏，供日志与定位耗时/回退分支）
    struct CcdOperationDiagnostics
    {
        uint64_t elapsedMs{ 0 };
        std::string branch;
        int32_t lastStatus{ 0 };
        size_t activePathsBefore{ 0 };
        size_t activePathsAfter{ 0 };
        bool targetActiveAfter{ false };
        int32_t queryStatus{ 0 };
    };

    // Win32 CCD 临时软断开与无损恢复管理器（严禁附带 SDC_SAVE_TO_DATABASE，保持 Windows 多屏持久布局库原封不动）
    class CcdSoftDisconnectManager
    {
    public:
        static CcdSoftDisconnectManager& Instance() noexcept;
        // 零锁原子标记：供 Crash 紧急恢复钩子在无分配、无互斥锁上下文中快速判断
        static bool HasDisconnectedDisplaysAtomic() noexcept;

        // 三态物理可用性探针（区分 Available / Unavailable / QueryFailed，绝不将 ERROR_ACCESS_DENIED 误判为拔线）
        TargetAvailabilityProbe ProbeTargetAvailability(std::wstring const& stableKey) const;
        // 返回当前软断开账本跟踪数量
        size_t TrackedCount() const noexcept;
        // 查询 QDC_ALL_PATHS 判断目标显示器物理线缆 / HPD 是否仍连接可用（ProbeTargetAvailability 薄封装）
        bool IsTargetPhysicallyAvailable(std::wstring const& stableKey) const;
        bool IsSoftDisconnected(std::wstring const& stableKey) const;

        // 临时软断开指定显示器（至少保留 1 块活跃物理屏，自动守护 (0,0) 主屏原点，不写系统数据库）
        bool SoftDisconnect(std::wstring const& stableKey, CcdOperationDiagnostics* outDiag = nullptr);
        // 恢复已软断开的显示器（完整还原位置、分辨率、刷新率及横/竖屏旋转方向）。
        // expectedRotationDegrees：权威期望旋转角（优先级：显式值 > 已知旋转缓存 > 软断开账本保存值）；
        // excludedMonitorKeys：必须保持异机/断开的其他显示器稳定键（与软断开账本中其余键取并集），
        //   存在排除集时绝不应用未过滤基线，也绝不走 SDC_USE_DATABASE_CURRENT。
        bool SoftReconnect(
            std::wstring const& stableKey,
            CcdOperationDiagnostics* outDiag = nullptr,
            std::optional<int> expectedRotationDegrees = std::nullopt,
            std::unordered_set<std::wstring> const& excludedMonitorKeys = {});
        // 确保目标显示器处于活跃状态（已活跃返回 true；在软断开账本中走 SoftReconnect；否则定向激活孤儿非活动物理屏）
        bool EnsureTargetActive(
            std::wstring const& stableKey,
            CcdOperationDiagnostics* outDiag = nullptr,
            std::optional<int> expectedRotationDegrees = std::nullopt,
            std::unordered_set<std::wstring> const& excludedMonitorKeys = {});
        // 已知旋转缓存（规范化稳定键 → 0/90/180/270）：由 CCD 元数据枚举 / SoftDisconnect / 此接口维护，
        // 供重连时在调用方未显式给出期望旋转时回退使用。
        void SetKnownDisplayRotation(std::wstring const& stableKey, int rotationDegrees);
        std::optional<int> GetKnownDisplayRotation(std::wstring const& stableKey) const;
        // 软断开期间确认物理线缆已拔除时清理内部记录
        void ForgetDisconnected(std::wstring const& stableKey) noexcept;
        // 退出进程或关闭功能开关时无损恢复全部软断开显示器
        void RestoreAll() noexcept;

    private:
        CcdSoftDisconnectManager() = default;
        ~CcdSoftDisconnectManager();
        CcdSoftDisconnectManager(CcdSoftDisconnectManager const&) = delete;
        CcdSoftDisconnectManager& operator=(CcdSoftDisconnectManager const&) = delete;
    };
} // namespace SystemDisplay
