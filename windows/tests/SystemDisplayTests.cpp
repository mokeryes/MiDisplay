#include "ScreenIpBinding.h"
#include "SystemDisplay.h"

#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
    void Expect(bool condition, std::string const& message)
    {
        if (!condition)
        {
            throw std::runtime_error(message);
        }
    }

    template <typename T>
    void ExpectEqual(T const& actual, T const& expected, std::string const& message = {})
    {
        if (!(actual == expected))
        {
            std::ostringstream oss;
            if (!message.empty())
            {
                oss << message << ": ";
            }
            oss << "value mismatch";
            throw std::runtime_error(oss.str());
        }
    }

    SystemDisplay::DisplayInfo MakeDisplay(
        std::wstring stableKey,
        std::wstring gdiName,
        std::wstring friendlyName,
        bool isBuiltin,
        bool isPrimary,
        int width,
        int height,
        int hz,
        int rotation,
        SystemDisplay::Rect bounds)
    {
        SystemDisplay::DisplayInfo d;
        d.stableKey = std::move(stableKey);
        d.gdiDeviceName = std::move(gdiName);
        d.friendlyName = std::move(friendlyName);
        d.isBuiltin = isBuiltin;
        d.isPrimary = isPrimary;
        d.pixelWidth = width;
        d.pixelHeight = height;
        d.refreshRateHz = hz;
        d.rotationDegrees = rotation;
        d.bounds = bounds;
        d.workArea = bounds;
        return d;
    }
} // namespace

int main()
{
    int total = 0;
    int failed = 0;

    auto check = [&](std::string const& name, auto&& body) {
        ++total;
        try
        {
            body();
            std::cout << "  ✓ " << name << "\n";
        }
        catch (std::exception const& ex)
        {
            ++failed;
            std::cerr << "  ✗ " << name << ": " << ex.what() << "\n";
        }
    };

    std::cout << "SystemDisplay & ScreenIpBinding:\n";

    // MARK: - 1. DisplayInfo & Spatial Tags

    check("DisplayInfo::IsPortrait & Subtitle：主屏/外接/内置/竖屏副标题格式化", [] {
        auto primary4k = MakeDisplay(
            L"EDID_1", L"\\\\.\\DISPLAY1", L"Redmi G Pro 27U",
            false, true, 3840, 2160, 160, 0, { 0, 0, 3840, 2160 });
        Expect(!primary4k.IsPortrait(), "横向 0° 不应判定为竖屏");
        ExpectEqual(primary4k.Subtitle(), std::wstring(L"\u4E3B\u5C4F \u00B7 3840\u00D72160 @ 160Hz"), "主屏副标题");

        auto portraitExt = MakeDisplay(
            L"EDID_2", L"\\\\.\\DISPLAY2", L"Redmi G Pro 27U",
            false, false, 2160, 3840, 144, 90, { 3840, 0, 6000, 3840 });
        Expect(portraitExt.IsPortrait(), "90° 旋转应判定为竖屏");
        ExpectEqual(portraitExt.Subtitle(), std::wstring(L"\u5916\u63A5 \u00B7 \u7AD6\u5C4F \u00B7 2160\u00D73840 @ 144Hz"), "竖屏副标题");

        auto portrait270 = MakeDisplay(
            L"EDID_3", L"\\\\.\\DISPLAY3", L"Side",
            false, false, 1440, 2560, 60, 270, { -1440, 0, 0, 2560 });
        Expect(portrait270.IsPortrait(), "270° 旋转应判定为竖屏");

        auto builtin = MakeDisplay(
            L"EDID_BUILTIN", L"\\\\.\\DISPLAY0", L"\u5185\u7F6E\u663E\u793A\u5668",
            true, false, 2560, 1600, 120, 0, { 0, 2160, 2560, 3760 });
        Expect(!builtin.IsPortrait(), "横向内置屏不应为竖屏");
        ExpectEqual(builtin.Subtitle(), std::wstring(L"\u5185\u7F6E \u00B7 2560\u00D71600 @ 120Hz"), "内置屏副标题");
    });

    check("PopulateSpatialTags：水平双屏/三屏与垂直上下屏方位标签计算（排除内置屏）", [] {
        // 水平三屏 + 1 内置屏
        std::vector<SystemDisplay::DisplayInfo> horiz = {
            MakeDisplay(L"BUILTIN", L"\\\\.\\DISPLAY0", L"Laptop", true, false, 1920, 1200, 60, 0, { -5000, 0, -3080, 1200 }),
            MakeDisplay(L"EXT_R", L"\\\\.\\DISPLAY3", L"Right", false, false, 2560, 1440, 144, 0, { 5120, 0, 7680, 1440 }),
            MakeDisplay(L"EXT_L", L"\\\\.\\DISPLAY1", L"Left", false, true, 2560, 1440, 160, 0, { 0, 0, 2560, 1440 }),
            MakeDisplay(L"EXT_M", L"\\\\.\\DISPLAY2", L"Mid", false, false, 2560, 1440, 120, 0, { 2560, 0, 5120, 1440 }),
        };
        SystemDisplay::PopulateSpatialTags(horiz);
        ExpectEqual(horiz[0].spatialTag, std::wstring(L""), "内置屏不应带空间标签");
        ExpectEqual(horiz[1].spatialTag, std::wstring(L"\u53F3\u5C4F"), "右侧屏应为右屏");
        ExpectEqual(horiz[2].spatialTag, std::wstring(L"\u5DE6\u5C4F"), "左侧屏应为左屏");
        ExpectEqual(horiz[3].spatialTag, std::wstring(L"\u4E2D\u5C4F"), "中间屏应为中屏");

        // 垂直上下双屏
        std::vector<SystemDisplay::DisplayInfo> vert = {
            MakeDisplay(L"EXT_BOT", L"\\\\.\\DISPLAY2", L"Bottom", false, true, 3840, 2160, 160, 0, { 0, 2160, 3840, 4320 }),
            MakeDisplay(L"EXT_TOP", L"\\\\.\\DISPLAY1", L"Top", false, false, 3840, 2160, 144, 0, { 0, 0, 3840, 2160 }),
        };
        SystemDisplay::PopulateSpatialTags(vert);
        ExpectEqual(vert[0].spatialTag, std::wstring(L"\u4E0B\u5C4F"), "下方屏应为下屏");
        ExpectEqual(vert[1].spatialTag, std::wstring(L"\u4E0A\u5C4F"), "上方屏应为上屏");

        // 镜像重合双屏不产生误导方位标签
        std::vector<SystemDisplay::DisplayInfo> mirrored = {
            MakeDisplay(L"M1", L"\\\\.\\DISPLAY1", L"M1", false, true, 1920, 1080, 60, 0, { 0, 0, 1920, 1080 }),
            MakeDisplay(L"M2", L"\\\\.\\DISPLAY2", L"M2", false, false, 1920, 1080, 60, 0, { 0, 0, 1920, 1080 }),
        };
        SystemDisplay::PopulateSpatialTags(mirrored);
        Expect(mirrored[0].spatialTag.empty() && mirrored[1].spatialTag.empty(), "重合镜像屏不应有方位标签");
    });

    check("FindDisplayAtPoint：多屏坐标命中测试", [] {
        std::vector<SystemDisplay::DisplayInfo> displays = {
            MakeDisplay(L"LEFT", L"\\\\.\\DISPLAY1", L"L", false, true, 1920, 1080, 160, 0, { 0, 0, 1920, 1080 }),
            MakeDisplay(L"RIGHT", L"\\\\.\\DISPLAY2", L"R", false, false, 1920, 1080, 144, 0, { 1920, 0, 3840, 1080 }),
        };
        auto hitL = SystemDisplay::FindDisplayAtPoint(displays, 500, 500);
        Expect(hitL.has_value() && hitL->stableKey == L"LEFT", "(500,500) 应命中 LEFT");
        auto hitR = SystemDisplay::FindDisplayAtPoint(displays, 1920, 0);
        Expect(hitR.has_value() && hitR->stableKey == L"RIGHT", "(1920,0) 边界应命中 RIGHT");
        auto miss = SystemDisplay::FindDisplayAtPoint(displays, -10, 10);
        Expect(!miss.has_value(), "(-10,10) 应未命中");
    });

    // MARK: - 2. DisplayIdentityMapper

    check("DisplayIdentityMapper::ExtractRefreshRateHz：大小写与歧义过滤", [] {
        ExpectEqual(SystemDisplay::DisplayIdentityMapper::ExtractRefreshRateHz(L"Redmi G Pro 27U 160Hz"), std::optional<int>(160));
        ExpectEqual(SystemDisplay::DisplayIdentityMapper::ExtractRefreshRateHz(L"Mi 144hz"), std::optional<int>(144));
        ExpectEqual(SystemDisplay::DisplayIdentityMapper::ExtractRefreshRateHz(L"Studio 120 HZ"), std::optional<int>(120));
        ExpectEqual(SystemDisplay::DisplayIdentityMapper::ExtractRefreshRateHz(L"Dual 160Hz (160hz)"), std::optional<int>(160));
        Expect(!SystemDisplay::DisplayIdentityMapper::ExtractRefreshRateHz(L"160Hz / 144Hz").has_value(), "多个不同刷新率应返回 nullopt");
        Expect(!SystemDisplay::DisplayIdentityMapper::ExtractRefreshRateHz(L"Redmi G Pro 27U").has_value(), "无刷新率应返回 nullopt");
        Expect(!SystemDisplay::DisplayIdentityMapper::ExtractRefreshRateHz(L"160HzPro").has_value(), "Hz 后紧跟字母应忽略");
        Expect(!SystemDisplay::DisplayIdentityMapper::ExtractRefreshRateHz(L"5Hz").has_value(), "非法低刷新率应忽略");
    });

    check("DisplayIdentityMapper::Resolve：内置屏过滤 + 显式 key + 160Hz/144Hz 名称智能匹配", [] {
        std::vector<SystemDisplay::DisplayInfo> displays = {
            MakeDisplay(L"BUILTIN_EDP", L"\\\\.\\DISPLAY0", L"Laptop", true, false, 2560, 1600, 120, 0, { -2560, 0, 0, 1600 }),
            MakeDisplay(L"EXT_A_144", L"\\\\.\\DISPLAY1", L"Redmi G Pro 27U", false, true, 3840, 2160, 144, 0, { 0, 0, 3840, 2160 }),
            MakeDisplay(L"EXT_B_160", L"\\\\.\\DISPLAY2", L"Redmi G Pro 27U", false, false, 3840, 2160, 160, 0, { 3840, 0, 7680, 2160 }),
        };

        // 两个未显式绑定的配置，按名称中的 160Hz vs 144Hz 精准配对（即使顺序与主屏相反）
        std::vector<SystemDisplay::MonitorIdentityEntry> monitors = {
            { "mon-160", L"Redmi 160Hz", L"", true },
            { "mon-144", L"Redmi 144hz", L"", true },
        };

        auto mapping = SystemDisplay::DisplayIdentityMapper::Resolve(displays, monitors);
        Expect(!mapping.monitorIdByDisplayKey.contains(L"BUILTIN_EDP"), "内置屏绝不能被映射到外接显示器配置");
        ExpectEqual(mapping.displayKeyByMonitorId.at("mon-160"), std::wstring(L"EXT_B_160"), "160Hz 应精准命中 EXT_B_160");
        ExpectEqual(mapping.displayKeyByMonitorId.at("mon-144"), std::wstring(L"EXT_A_144"), "144Hz 应精准命中 EXT_A_144");
        ExpectEqual(
            SystemDisplay::DisplayIdentityMapper::ResolvedDisplayTitle(displays[2], monitors, mapping),
            std::wstring(L"Redmi 160Hz"),
            "ResolvedDisplayTitle 应展示自定义名称");
        ExpectEqual(
            SystemDisplay::DisplayIdentityMapper::ResolvedDisplayTitle(displays[0], monitors, mapping),
            std::wstring(L"Laptop"),
            "内置屏应保持系统名称");

        // 显式 linkedDisplayKey 覆盖刷新率提示
        monitors[0].linkedDisplayKey = L"EXT_A_144";
        monitors[1].linkedDisplayKey = L"EXT_B_160";
        auto explicitMap = SystemDisplay::DisplayIdentityMapper::Resolve(displays, monitors);
        ExpectEqual(explicitMap.displayKeyByMonitorId.at("mon-160"), std::wstring(L"EXT_A_144"), "显式绑定优先级应高于 Hz 提示");
        ExpectEqual(explicitMap.displayKeyByMonitorId.at("mon-144"), std::wstring(L"EXT_B_160"), "显式绑定应精确命中");
    });

    check("DisplayIdentityMapper::Resolve：离线/未知 key 绝不盲目劫持其他屏幕，仅未绑定配置参与自动配对", [] {
        std::vector<SystemDisplay::DisplayInfo> displays = {
            MakeDisplay(L"BUILTIN", L"\\\\.\\DISPLAY0", L"Built-in", true, false, 1920, 1200, 60, 0, { 0, 0, 1920, 1200 }),
            MakeDisplay(L"EXT_RIGHT", L"\\\\.\\DISPLAY2", L"Right", false, false, 2560, 1440, 60, 0, { 2560, 0, 5120, 1440 }),
            MakeDisplay(L"EXT_PRIMARY", L"\\\\.\\DISPLAY1", L"Primary", false, true, 2560, 1440, 60, 0, { 0, 0, 2560, 1440 }),
        };

        // mon-stale 显式绑定了已断开的屏幕 key，mon-fresh 未显式绑定：
        // 未绑定配置按确定性顺序匹配主屏 EXT_PRIMARY；显式绑定已断开的 mon-stale 必须保持未映射，绝不劫持 EXT_RIGHT！
        std::vector<SystemDisplay::MonitorIdentityEntry> monitors = {
            { "mon-stale", L"Old Monitor", L"OFFLINE_OR_UNKNOWN_KEY", true },
            { "mon-fresh", L"Fresh Monitor", L"", true },
        };

        auto mapping = SystemDisplay::DisplayIdentityMapper::Resolve(displays, monitors);
        Expect(!mapping.monitorIdByDisplayKey.contains(L"BUILTIN"), "内置屏始终排除");
        ExpectEqual(mapping.displayKeyByMonitorId.at("mon-fresh"), std::wstring(L"EXT_PRIMARY"), "未绑定配置优先匹配主屏");
        Expect(!mapping.displayKeyByMonitorId.contains("mon-stale"), "显式绑定已离线屏幕的配置绝不能劫持其他在线屏幕");
        Expect(!mapping.monitorIdByDisplayKey.contains(L"EXT_RIGHT"), "未认领的 EXT_RIGHT 绝不能被离线配置占用");

        // 显式指向内置屏 key 时同样绝不绑定内置屏，且不劫持其他屏幕
        std::vector<SystemDisplay::MonitorIdentityEntry> builtinAttempt = {
            { "mon-bad", L"Bad", L"BUILTIN", true },
        };
        auto m2 = SystemDisplay::DisplayIdentityMapper::Resolve(displays, builtinAttempt);
        Expect(!m2.monitorIdByDisplayKey.contains(L"BUILTIN"), "显式指向内置屏 key 也绝不能映射内置屏");
        Expect(!m2.displayKeyByMonitorId.contains("mon-bad"), "显式指向无效/内置 key 不得盲目回退劫持外接屏");
    });

    check("DisplayIdentityMapper::ExtractOrientationHint：竖/横关键字识别与歧义回退", [] {
        using Hint = SystemDisplay::DisplayIdentityMapper::OrientationHint;
        auto hint = [](std::wstring const& n) { return SystemDisplay::DisplayIdentityMapper::ExtractOrientationHint(n); };
        Expect(hint(L"竖屏") == Hint::Portrait, "竖屏 -> Portrait");
        Expect(hint(L"副屏-竖向") == Hint::Portrait, "副屏-竖向 -> Portrait");
        Expect(hint(L"纵向屏") == Hint::Portrait, "纵向 -> Portrait");
        Expect(hint(L"  Portrait Monitor ") == Hint::Portrait, "Portrait Monitor -> Portrait");
        Expect(hint(L"VERTICAL") == Hint::Portrait, "VERTICAL -> Portrait");
        Expect(hint(L"横屏") == Hint::Landscape, "横屏 -> Landscape");
        Expect(hint(L"主屏 Landscape") == Hint::Landscape, "主屏 Landscape -> Landscape");
        Expect(hint(L"Horizontal") == Hint::Landscape, "Horizontal -> Landscape");
        Expect(hint(L"Redmi G Pro 27U") == Hint::None, "无方向关键字 -> None");
        Expect(hint(L"横屏/竖屏") == Hint::None, "同时含横屏与竖屏 -> None");
        Expect(hint(L"") == Hint::None, "空名称 -> None");
        // P2 收紧：单字「竖」/「横」仅整名匹配，不误伤 横店 / 纵横
        Expect(hint(L"\u6A2A\u5E97") == Hint::None, "横店 -> None");
        Expect(hint(L"\u7EB5\u6A2A") == Hint::None, "纵横 -> None");
        Expect(hint(L"\u7AD6") == Hint::Portrait, "竖 -> Portrait");
        Expect(hint(L"\u7AD6\u5C4F") == Hint::Portrait, "竖屏 -> Portrait");
        Expect(hint(L"\u7AD6\u653E") == Hint::Portrait, "竖放 -> Portrait");
        Expect(hint(L"\u6A2A") == Hint::Landscape, "横 -> Landscape");
        Expect(hint(L"\u6A2A\u5C4F") == Hint::Landscape, "横屏 -> Landscape");
        Expect(hint(L"\u6A2A\u653E") == Hint::Landscape, "横放 -> Landscape");
    });

    check("DisplayIdentityMapper::Resolve：未绑定 竖屏/横屏 按方向配对，击败主屏优先交叉绑定陷阱", [] {
        std::vector<SystemDisplay::DisplayInfo> displays = {
            MakeDisplay(L"XMI27B3_LANDSCAPE", L"\\\\.\\DISPLAY1", L"Redmi G Pro 27U", false, true, 2560, 1440, 160, 0, { 0, 0, 2560, 1440 }),
            MakeDisplay(L"XMI27B3_PORTRAIT", L"\\\\.\\DISPLAY2", L"Redmi G Pro 27U", false, false, 1440, 2560, 160, 90, { 2560, 0, 4000, 2560 }),
        };
        std::vector<SystemDisplay::MonitorIdentityEntry> monitors = {
            { "mon-portrait", L"竖屏", L"", true },
            { "mon-landscape", L"横屏", L"", true },
        };
        auto mapping = SystemDisplay::DisplayIdentityMapper::Resolve(displays, monitors);
        ExpectEqual(mapping.displayKeyByMonitorId.at("mon-portrait"), std::wstring(L"XMI27B3_PORTRAIT"), "竖屏 -> 竖屏幕");
        ExpectEqual(mapping.displayKeyByMonitorId.at("mon-landscape"), std::wstring(L"XMI27B3_LANDSCAPE"), "横屏 -> 横屏幕");
        ExpectEqual(mapping.monitorIdByDisplayKey.at(L"XMI27B3_PORTRAIT"), std::string("mon-portrait"));
        ExpectEqual(mapping.monitorIdByDisplayKey.at(L"XMI27B3_LANDSCAPE"), std::string("mon-landscape"));
    });

    check("DisplayIdentityMapper::Resolve：交叉颠倒的 linkedDisplayKey 自愈，正常显式绑定不被触碰", [] {
        std::vector<SystemDisplay::DisplayInfo> displays = {
            MakeDisplay(L"XMI27B3_LANDSCAPE", L"\\\\.\\DISPLAY1", L"Redmi G Pro 27U", false, true, 2560, 1440, 160, 0, { 0, 0, 2560, 1440 }),
            MakeDisplay(L"XMI27B3_PORTRAIT", L"\\\\.\\DISPLAY2", L"Redmi G Pro 27U", false, false, 1440, 2560, 160, 90, { 2560, 0, 4000, 2560 }),
        };

        // 颠倒：竖屏 -> 横屏幕，横屏 -> 竖屏幕 => 自愈互换
        std::vector<SystemDisplay::MonitorIdentityEntry> inverted = {
            { "mon-portrait", L"竖屏", L"XMI27B3_LANDSCAPE", true },
            { "mon-landscape", L"横屏", L"XMI27B3_PORTRAIT", true },
        };
        auto healed = SystemDisplay::DisplayIdentityMapper::Resolve(displays, inverted);
        ExpectEqual(healed.displayKeyByMonitorId.at("mon-portrait"), std::wstring(L"XMI27B3_PORTRAIT"), "竖屏自愈 -> 竖屏幕");
        ExpectEqual(healed.displayKeyByMonitorId.at("mon-landscape"), std::wstring(L"XMI27B3_LANDSCAPE"), "横屏自愈 -> 横屏幕");
        ExpectEqual(healed.monitorIdByDisplayKey.at(L"XMI27B3_PORTRAIT"), std::string("mon-portrait"));
        ExpectEqual(healed.monitorIdByDisplayKey.at(L"XMI27B3_LANDSCAPE"), std::string("mon-landscape"));

        // 正确的显式绑定保持不变
        std::vector<SystemDisplay::MonitorIdentityEntry> correct = {
            { "mon-portrait", L"竖屏", L"XMI27B3_PORTRAIT", true },
            { "mon-landscape", L"横屏", L"XMI27B3_LANDSCAPE", true },
        };
        auto keep = SystemDisplay::DisplayIdentityMapper::Resolve(displays, correct);
        ExpectEqual(keep.displayKeyByMonitorId.at("mon-portrait"), std::wstring(L"XMI27B3_PORTRAIT"));
        ExpectEqual(keep.displayKeyByMonitorId.at("mon-landscape"), std::wstring(L"XMI27B3_LANDSCAPE"));

        // 名称无方向提示：即便绑定“看似颠倒”也绝不触碰用户显式绑定
        std::vector<SystemDisplay::MonitorIdentityEntry> noHint = {
            { "mon-a", L"Redmi A", L"XMI27B3_LANDSCAPE", true },
            { "mon-b", L"Redmi B", L"XMI27B3_PORTRAIT", true },
        };
        auto untouched = SystemDisplay::DisplayIdentityMapper::Resolve(displays, noHint);
        ExpectEqual(untouched.displayKeyByMonitorId.at("mon-a"), std::wstring(L"XMI27B3_LANDSCAPE"), "无方向提示不得自愈");
        ExpectEqual(untouched.displayKeyByMonitorId.at("mon-b"), std::wstring(L"XMI27B3_PORTRAIT"), "无方向提示不得自愈");

        // 仅一侧有方向提示（另一侧无）：不触碰
        std::vector<SystemDisplay::MonitorIdentityEntry> oneHint = {
            { "mon-a", L"竖屏", L"XMI27B3_LANDSCAPE", true },
            { "mon-b", L"Redmi B", L"XMI27B3_PORTRAIT", true },
        };
        auto oneSide = SystemDisplay::DisplayIdentityMapper::Resolve(displays, oneHint);
        ExpectEqual(oneSide.displayKeyByMonitorId.at("mon-a"), std::wstring(L"XMI27B3_LANDSCAPE"), "单侧提示不得自愈");
        ExpectEqual(oneSide.displayKeyByMonitorId.at("mon-b"), std::wstring(L"XMI27B3_PORTRAIT"), "单侧提示不得自愈");
    });

    check("DisplayIdentityMapper::Resolve：manualDisplayOverride 阻止自愈撤销手动互换，未标记时仍自愈", [] {
        std::vector<SystemDisplay::DisplayInfo> displays = {
            MakeDisplay(L"XMI27B3_LANDSCAPE", L"\\\\.\\DISPLAY1", L"Redmi G Pro 27U", false, true, 2560, 1440, 160, 0, { 0, 0, 2560, 1440 }),
            MakeDisplay(L"XMI27B3_PORTRAIT", L"\\\\.\\DISPLAY2", L"Redmi G Pro 27U", false, false, 1440, 2560, 160, 90, { 2560, 0, 4000, 2560 }),
        };

        // 用户手动互换（两侧均标记）：即便与名称方向提示相反也必须保持
        std::vector<SystemDisplay::MonitorIdentityEntry> manual = {
            { "mon-portrait", L"竖屏", L"XMI27B3_LANDSCAPE", true, true },
            { "mon-landscape", L"横屏", L"XMI27B3_PORTRAIT", true, true },
        };
        auto kept = SystemDisplay::DisplayIdentityMapper::Resolve(displays, manual);
        ExpectEqual(kept.displayKeyByMonitorId.at("mon-portrait"), std::wstring(L"XMI27B3_LANDSCAPE"), "手动互换后竖屏保持绑定横屏幕");
        ExpectEqual(kept.displayKeyByMonitorId.at("mon-landscape"), std::wstring(L"XMI27B3_PORTRAIT"), "手动互换后横屏保持绑定竖屏幕");

        // 未标记：仍自愈
        std::vector<SystemDisplay::MonitorIdentityEntry> automatic = manual;
        for (auto& m : automatic) m.manualDisplayOverride = false;
        auto healed = SystemDisplay::DisplayIdentityMapper::Resolve(displays, automatic);
        ExpectEqual(healed.displayKeyByMonitorId.at("mon-portrait"), std::wstring(L"XMI27B3_PORTRAIT"), "未标记仍自愈 -> 竖屏幕");
        ExpectEqual(healed.displayKeyByMonitorId.at("mon-landscape"), std::wstring(L"XMI27B3_LANDSCAPE"), "未标记仍自愈 -> 横屏幕");
    });

    check("SmartMonitorCatalog：EDID 硬件 ID 提取、XMI27B3 白名单与普通外接屏零误绑隔离", [] {
        using SystemDisplay::SmartMonitorCatalog;
        using SystemDisplay::DisplayInfo;
        using SystemDisplay::DisplayTransportFamily;

        ExpectEqual(
            SmartMonitorCatalog::ExtractEdidHardwareId(L"\\\\?\\DISPLAY#XMI27B3#5&1a2b3c&0&UID4352#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}"),
            std::wstring(L"XMI27B3"),
            "标准 PnP monitorDevicePath 应提取 XMI27B3");
        ExpectEqual(
            SmartMonitorCatalog::ExtractEdidHardwareId(L"\\\\?\\display#xmi27b2#5&deadbeef&0&UID256#{e6f07b5f}"),
            std::wstring(L"XMI27B2"),
            "大小写不敏感并规范化为大写 XMI27B2");
        ExpectEqual(
            SmartMonitorCatalog::ExtractEdidHardwareId(L"DISPLAY\\xmi27b3\\5&1a2b3c"),
            std::wstring(L"XMI27B3"),
            "反斜杠路径格式应提取 XMI27B3");
        ExpectEqual(
            SmartMonitorCatalog::ExtractEdidHardwareId(L"\\\\.\\DISPLAY1"),
            std::wstring(L""),
            "GDI 兜底名称不含 EDID 硬件 ID");

        Expect(SmartMonitorCatalog::IsSupportedSmartMonitor(
            L"\\\\?\\DISPLAY#XMI27B3#5&1a2b3c&0&UID4352#{e6f07b5f}"), "XMI27B3 (Redmi G Pro 27U) 应在白名单内");
        Expect(!SmartMonitorCatalog::IsSupportedSmartMonitor(
            L"\\\\?\\DISPLAY#XMI27B2#5&1a2b3c&0&UID4352#{e6f07b5f}"), "XMI27B2 普通 2K 屏必须排除在白名单外");
        Expect(!SmartMonitorCatalog::IsSupportedSmartMonitor(L"\\\\.\\DISPLAY1"), "GDI 兜底路径不在白名单内");

        auto smart27u = DisplayInfo::FromHardware(
            L"\\\\?\\DISPLAY#XMI27B3#5&1111&0&UID4352#{e6f07b5f}", L"\\\\.\\DISPLAY1", L"Redmi G Pro 27U",
            false, true, 3840, 2160, 160, 0, { 0, 0, 3840, 2160 }, DisplayTransportFamily::Dp);
        auto ordinary2k = DisplayInfo::FromHardware(
            L"\\\\?\\DISPLAY#XMI27B2#5&2222&0&UID256#{e6f07b5f}", L"\\\\.\\DISPLAY2", L"Redmi 27 2K",
            false, false, 2560, 1440, 165, 0, { 3840, 0, 6400, 1440 }, DisplayTransportFamily::Hdmi);
        Expect(smart27u.isSmartMonitor && smart27u.IsConfigurableSmartMonitor(), "27U 应判定为可配置智能屏");
        Expect(!ordinary2k.isSmartMonitor && !ordinary2k.IsConfigurableSmartMonitor(), "XMI27B2 必须判定为不可配置普通屏");

        // 场景：仅插着普通屏 XMI27B2，同时已保存一台无线在线的 27U 配置（无论显式绑定还是未绑定）
        std::vector<DisplayInfo> onlyOrdinary = { ordinary2k };
        std::vector<SystemDisplay::MonitorIdentityEntry> savedMonitors = {
            { "mon-unlinked", L"Redmi 165Hz", L"", true },
            { "mon-explicit-ord", L"Bad Explicit", ordinary2k.stableKey, true },
        };
        auto mapOrd = SystemDisplay::DisplayIdentityMapper::Resolve(onlyOrdinary, savedMonitors);
        Expect(mapOrd.displayKeyByMonitorId.empty(), "普通外接屏绝不能被任何配置绑定或劫持");
        Expect(mapOrd.monitorIdByDisplayKey.empty(), "普通外接屏反向表必须为空");
        Expect(!SystemDisplay::DisplayIdentityMapper::ResolveMonitorAtDisplay(
            ordinary2k.stableKey, onlyOrdinary, savedMonitors).has_value(),
            "光标停在普通外接屏必须放行给系统");
        ExpectEqual(
            SystemDisplay::DisplayIdentityMapper::ResolvedDisplayTitle(ordinary2k, savedMonitors, mapOrd),
            std::wstring(L"Redmi 27 2K"),
            "普通外接屏标题应保持系统名称");

        // 场景：一台 27U + 一台普通屏 XMI27B2，不可互换绑定
        std::vector<DisplayInfo> mixed = { smart27u, ordinary2k };
        Expect(!SystemDisplay::DisplayIdentityMapper::CanSwapBindings(mixed, savedMonitors),
            "1 台智能屏 + 1 台普通屏不可互换绑定");
    });

    check("DisplayIdentityMapper：CanSwapBindings & SwapBindings & ResolveMonitorAtDisplay", [] {
        std::vector<SystemDisplay::DisplayInfo> displays = {
            MakeDisplay(L"BUILTIN", L"\\\\.\\DISPLAY0", L"Laptop", true, false, 1920, 1200, 60, 0, { -1920, 0, 0, 1200 }),
            MakeDisplay(L"EXT_1", L"\\\\.\\DISPLAY1", L"Mon A", false, true, 3840, 2160, 160, 0, { 0, 0, 3840, 2160 }),
            MakeDisplay(L"EXT_2", L"\\\\.\\DISPLAY2", L"Mon B", false, false, 3840, 2160, 144, 0, { 3840, 0, 7680, 2160 }),
        };
        std::vector<SystemDisplay::MonitorIdentityEntry> monitors = {
            { "m1", L"Left", L"EXT_1", true },
            { "m2", L"Right", L"EXT_2", false },
        };

        Expect(SystemDisplay::DisplayIdentityMapper::CanSwapBindings(displays, monitors), "两台已映射外接屏应支持互换");
        auto swapped = SystemDisplay::DisplayIdentityMapper::SwapBindings(displays, monitors);
        Expect(swapped.has_value(), "SwapBindings 应返回互换结果");
        ExpectEqual(swapped->at("m1"), std::wstring(L"EXT_2"), "m1 互换后应指向 EXT_2");
        ExpectEqual(swapped->at("m2"), std::wstring(L"EXT_1"), "m2 互换后应指向 EXT_1");

        // 单台配置不可互换
        Expect(!SystemDisplay::DisplayIdentityMapper::CanSwapBindings(displays, { monitors[0] }), "单台配置不可互换");

        // 光标所在屏幕目标解析
        Expect(!SystemDisplay::DisplayIdentityMapper::ResolveMonitorAtDisplay(L"BUILTIN", displays, monitors).has_value(), "内置屏放行");
        ExpectEqual(
            SystemDisplay::DisplayIdentityMapper::ResolveMonitorAtDisplay(L"EXT_1", displays, monitors),
            std::optional<std::string>("m1"),
            "在线外接屏应命中 m1");
        Expect(!SystemDisplay::DisplayIdentityMapper::ResolveMonitorAtDisplay(L"EXT_2", displays, monitors).has_value(), "离线配置应返回 nullopt");
    });

    // MARK: - 3. ScreenIpBinding

    check("ScreenIpBinding::ReconcileDiscoveredIps：自动对账、待分配池与显式解绑保护", [] {
        std::vector<SystemDisplay::DisplayInfo> displays = {
            MakeDisplay(L"BUILTIN", L"\\\\.\\DISPLAY0", L"Laptop", true, false, 1920, 1200, 60, 0, { -1920, 0, 0, 1200 }),
            MakeDisplay(L"EXT_1", L"\\\\.\\DISPLAY1", L"Redmi Left", false, true, 3840, 2160, 160, 0, { 0, 0, 3840, 2160 }),
            MakeDisplay(L"EXT_2", L"\\\\.\\DISPLAY2", L"Redmi Right", false, false, 3840, 2160, 144, 0, { 3840, 0, 7680, 2160 }),
        };

        // 扫出 3 个 IP（含 1 个裸 IP 和 1 个重复 IP）
        auto r1 = ScreenIpBinding::ReconcileDiscoveredIps(
            { "192.168.1.10", "192.168.1.20:5555", "192.168.1.10:5555", "192.168.1.30" },
            displays,
            {},
            {});
        Expect(r1.changed, "首次对账应标记 changed");
        ExpectEqual(r1.profiles.size(), size_t(2), "2 块外接屏应自动创建 2 个配置");
        ExpectEqual(r1.profiles[0].linkedDisplayKey, std::wstring(L"EXT_1"));
        ExpectEqual(r1.profiles[0].adbAddress, std::string("192.168.1.10:5555"));
        Expect(r1.profiles[0].adbEnabled, "自动关联后应开启 adbEnabled");
        ExpectEqual(r1.profiles[1].linkedDisplayKey, std::wstring(L"EXT_2"));
        ExpectEqual(r1.profiles[1].adbAddress, std::string("192.168.1.20:5555"));
        ExpectEqual(r1.unassignedIps.size(), size_t(1), "超出外接屏数量的第 3 个 IP 应进待分配池");
        ExpectEqual(r1.unassignedIps[0], std::string("192.168.1.30:5555"));

        // 显式解绑过的 IP 再次扫出时不应自动塞回空闲屏幕，应进入待分配池
        auto r2 = ScreenIpBinding::ReconcileDiscoveredIps(
            { "192.168.1.99" },
            displays,
            {},
            {},
            { "192.168.1.99:5555" });
        Expect(r2.changed, "显式解绑 IP 进入待分配池应标记 changed");
        Expect(r2.profiles.empty(), "显式解绑 IP 不应自动绑定到屏幕");
        ExpectEqual(r2.unassignedIps.size(), size_t(1));
        ExpectEqual(r2.unassignedIps[0], std::string("192.168.1.99:5555"));
    });

    check("ScreenIpBinding::BindIpToScreen：待分配池拖入空屏/已占屏与内置屏拦截", [] {
        std::vector<SystemDisplay::DisplayInfo> displays = {
            MakeDisplay(L"BUILTIN", L"\\\\.\\DISPLAY0", L"Laptop", true, false, 1920, 1200, 60, 0, { -1920, 0, 0, 1200 }),
            MakeDisplay(L"EXT_1", L"\\\\.\\DISPLAY1", L"Redmi Left", false, true, 3840, 2160, 160, 0, { 0, 0, 3840, 2160 }),
            MakeDisplay(L"EXT_2", L"\\\\.\\DISPLAY2", L"Redmi Right", false, false, 3840, 2160, 144, 0, { 3840, 0, 7680, 2160 }),
        };

        // 拖入内置屏被忽略
        auto ignored = ScreenIpBinding::BindIpToScreen(
            L"BUILTIN", "192.168.1.50", displays, {}, { "192.168.1.50:5555" });
        Expect(!ignored.changed, "拖入内置屏必须被忽略");

        // 拖入空屏幕 EXT_1
        auto b1 = ScreenIpBinding::BindIpToScreen(
            L"EXT_1", "192.168.1.50", displays, {}, { "192.168.1.50:5555", "192.168.1.60:5555" });
        Expect(b1.changed, "拖入空屏幕应成功");
        ExpectEqual(b1.profiles.size(), size_t(1));
        ExpectEqual(b1.profiles[0].adbAddress, std::string("192.168.1.50:5555"));
        Expect(b1.profiles[0].adbEnabled, "应自动开启 adbEnabled");
        ExpectEqual(b1.unassignedIps.size(), size_t(1));
        ExpectEqual(b1.unassignedIps[0], std::string("192.168.1.60:5555"));

        // 拖入另一个 IP 覆盖 EXT_1，原 IP 自动退回待分配池
        auto b2 = ScreenIpBinding::BindIpToScreen(
            L"EXT_1", "192.168.1.60:5555", displays, b1.profiles, b1.unassignedIps);
        Expect(b2.changed, "覆盖绑定应成功");
        ExpectEqual(b2.profiles[0].adbAddress, std::string("192.168.1.60:5555"));
        ExpectEqual(b2.unassignedIps.size(), size_t(1));
        ExpectEqual(b2.unassignedIps[0], std::string("192.168.1.50:5555"));
    });

    check("ScreenIpBinding::MoveOrSwapScreenBinding：两屏拖拽原子互换与空屏迁移（BLE 凭据随同不拆散）", [] {
        std::vector<SystemDisplay::DisplayInfo> displays = {
            MakeDisplay(L"EXT_A", L"\\\\.\\DISPLAY1", L"Left", false, true, 3840, 2160, 160, 0, { 0, 0, 3840, 2160 }),
            MakeDisplay(L"EXT_B", L"\\\\.\\DISPLAY2", L"Right", false, false, 3840, 2160, 144, 0, { 3840, 0, 7680, 2160 }),
        };

        ScreenIpBinding::BindableProfile profA;
        profA.id = "mon-a";
        profA.name = L"Monitor A";
        profA.linkedDisplayKey = L"EXT_A";
        profA.adbEnabled = true;
        profA.adbAddress = "192.168.1.11:5555";
        profA.bleEnabled = true;
        profA.bleDeviceId = "A1B2C3D4";
        profA.bleToken = "TokenAlphaSecret";
        profA.bleAddress = "AA:BB:CC:DD:EE:01";

        ScreenIpBinding::BindableProfile profB;
        profB.id = "mon-b";
        profB.name = L"Monitor B";
        profB.linkedDisplayKey = L"EXT_B";
        profB.adbEnabled = true;
        profB.adbAddress = "192.168.1.22:5555";
        profB.bleEnabled = true;
        profB.bleDeviceId = "DEADBEEF";
        profB.bleToken = "TokenBetaSecret";
        profB.bleAddress = "AA:BB:CC:DD:EE:02";

        // 1. 屏幕 A -> 屏幕 B 原子互换
        auto swapped = ScreenIpBinding::MoveOrSwapScreenBinding(
            L"EXT_A", L"EXT_B", displays, { profA, profB });
        Expect(swapped.changed, "两块已绑定屏幕互换应成功");

        auto onA = ScreenIpBinding::FindProfileForScreen(L"EXT_A", displays, swapped.profiles);
        auto onB = ScreenIpBinding::FindProfileForScreen(L"EXT_B", displays, swapped.profiles);
        Expect(onA.has_value() && onB.has_value(), "互换后两块屏幕均应有配置");

        // EXT_B 上现在是完整的 profA（ADB + BLE 全部一起移动）
        ExpectEqual(onB->id, std::string("mon-a"));
        ExpectEqual(onB->adbAddress, std::string("192.168.1.11:5555"));
        ExpectEqual(onB->bleDeviceId, std::string("A1B2C3D4"));
        ExpectEqual(onB->bleToken, std::string("TokenAlphaSecret"));
        ExpectEqual(onB->bleAddress, std::string("AA:BB:CC:DD:EE:01"));

        // EXT_A 上现在是完整的 profB
        ExpectEqual(onA->id, std::string("mon-b"));
        ExpectEqual(onA->adbAddress, std::string("192.168.1.22:5555"));
        ExpectEqual(onA->bleDeviceId, std::string("DEADBEEF"));
        ExpectEqual(onA->bleToken, std::string("TokenBetaSecret"));
        ExpectEqual(onA->bleAddress, std::string("AA:BB:CC:DD:EE:02"));

        // 2. 屏幕 A -> 空屏幕 B 整体迁移
        auto moved = ScreenIpBinding::MoveOrSwapScreenBinding(
            L"EXT_A", L"EXT_B", displays, { profA });
        Expect(moved.changed, "迁移至空屏幕应成功");
        auto afterMoveA = ScreenIpBinding::FindProfileForScreen(L"EXT_A", displays, moved.profiles);
        auto afterMoveB = ScreenIpBinding::FindProfileForScreen(L"EXT_B", displays, moved.profiles);
        Expect(!afterMoveA.has_value(), "迁移后源屏幕 A 应变为空");
        Expect(afterMoveB.has_value(), "迁移后目标屏幕 B 应持有原 A 的完整配置");
        ExpectEqual(afterMoveB->adbAddress, std::string("192.168.1.11:5555"));
        ExpectEqual(afterMoveB->bleDeviceId, std::string("A1B2C3D4"));
        ExpectEqual(afterMoveB->bleToken, std::string("TokenAlphaSecret"));

        // 3. 同屏拖放忽略
        auto sameScreen = ScreenIpBinding::MoveOrSwapScreenBinding(
            L"EXT_A", L"EXT_A", displays, { profA });
        Expect(!sameScreen.changed, "同屏拖放应忽略");
    });

    check("ScreenIpBinding::UnbindScreenIp：解绑回到待分配池、空壳清理与保留蓝牙配置", [] {
        std::vector<SystemDisplay::DisplayInfo> displays = {
            MakeDisplay(L"EXT_A", L"\\\\.\\DISPLAY1", L"Left", false, true, 3840, 2160, 160, 0, { 0, 0, 3840, 2160 }),
            MakeDisplay(L"EXT_B", L"\\\\.\\DISPLAY2", L"Right", false, false, 3840, 2160, 144, 0, { 3840, 0, 7680, 2160 }),
        };

        // 纯 ADB 配置（无蓝牙）：解绑后清理空壳配置
        ScreenIpBinding::BindableProfile adbOnly;
        adbOnly.id = "adb-only";
        adbOnly.linkedDisplayKey = L"EXT_A";
        adbOnly.adbEnabled = true;
        adbOnly.adbAddress = "192.168.1.10:5555";

        auto u1 = ScreenIpBinding::UnbindScreenIp(L"EXT_A", displays, { adbOnly }, {});
        Expect(u1.state.changed, "解绑纯 ADB 配置应标记 changed");
        Expect(u1.removedEmptyProfile, "未配蓝牙的空壳配置应被清理");
        Expect(u1.state.profiles.empty(), "清理后配置列表应为空");
        ExpectEqual(u1.unboundIp, std::optional<std::string>("192.168.1.10:5555"));
        ExpectEqual(u1.state.unassignedIps.size(), size_t(1));
        ExpectEqual(u1.state.unassignedIps[0], std::string("192.168.1.10:5555"));

        // 双通道配置（ADB + 已配对 BLE）：解绑 IP 后保留蓝牙配置
        ScreenIpBinding::BindableProfile dual;
        dual.id = "dual-1";
        dual.linkedDisplayKey = L"EXT_B";
        dual.adbEnabled = true;
        dual.adbAddress = "192.168.1.20:5555";
        dual.bleEnabled = true;
        dual.bleDeviceId = "A3F91C02";
        dual.bleToken = "CustomPairedToken";

        auto u2 = ScreenIpBinding::UnbindScreenIp(L"EXT_B", displays, { dual }, u1.state.unassignedIps);
        Expect(u2.state.changed, "解绑双通道配置 IP 应标记 changed");
        Expect(!u2.removedEmptyProfile, "已配对蓝牙的配置绝不能被误删");
        ExpectEqual(u2.state.profiles.size(), size_t(1));
        Expect(!u2.state.profiles[0].adbEnabled && u2.state.profiles[0].adbAddress.empty(), "ADB 应关闭并清空");
        Expect(u2.state.profiles[0].bleEnabled && u2.state.profiles[0].bleDeviceId == "A3F91C02", "蓝牙凭据应完好保留");
        ExpectEqual(u2.state.unassignedIps.size(), size_t(2));
    });

    check("ScreenIpBinding::IsBluetoothCardUnlocked：蓝牙卡片二阶段解锁状态机", [] {
        // 阶段 1：全新默认配置，ADB 未连通 -> 锁定
        ScreenIpBinding::BindableProfile fresh;
        Expect(!ScreenIpBinding::IsBluetoothCardUnlocked(fresh, false), "未连 ADB 且未配对蓝牙应锁定");
        Expect(!ScreenIpBinding::IsBluetoothCardUnlocked(false, false, "", BleProtocol::kDefaultBleToken), "原始参数版应锁定");

        // 阶段 1 -> 2：无线 ADB 连通 -> 解锁
        Expect(ScreenIpBinding::IsBluetoothCardUnlocked(fresh, true), "ADB 连通后应解锁蓝牙卡片");
        Expect(ScreenIpBinding::IsBluetoothCardUnlocked(true, false, "", BleProtocol::kDefaultBleToken), "ADB 已连时应解锁");

        // 阶段 2 持久化：配好蓝牙凭据后，即使关闭无线 ADB 开关且 ADB 未连通，蓝牙卡片依然解锁
        ScreenIpBinding::BindableProfile paired;
        paired.adbEnabled = false;
        paired.bleEnabled = true;
        paired.bleDeviceId = "A3F9-1C02";
        paired.bleToken = "ProvisionedRandomToken99";
        Expect(ScreenIpBinding::IsBluetoothCardUnlocked(paired, false), "配好蓝牙后关闭 ADB 仍须保持解锁");
        Expect(ScreenIpBinding::IsBluetoothCardUnlocked(false, true, "A3F9-1C02", "ProvisionedRandomToken99"), "参数版配好蓝牙后保持解锁");

        // 即使临时关闭 bleEnabled 开关，只要仍持有已配对短 ID / 自定义 Token，卡片仍保持解锁便于重新启用
        paired.bleEnabled = false;
        Expect(ScreenIpBinding::IsBluetoothCardUnlocked(paired, false), "已配对凭据即使临时关闭开关仍保持解锁");

        // 非法空 Token 且无 ADB -> 锁定
        Expect(!ScreenIpBinding::IsBluetoothCardUnlocked(false, true, "A3F91C02", ""), "空 Token 无效且无 ADB 时应锁定");
    });

    check("ScreenIpBinding：普通非智能外接屏拦截与离线无线配置 IP 保留保护", [] {
        auto smart27u = SystemDisplay::DisplayInfo::FromHardware(
            L"\\\\?\\DISPLAY#XMI27B3#5&1111&0&UID4352#{e6f07b5f}", L"\\\\.\\DISPLAY1", L"Redmi G Pro 27U",
            false, true, 3840, 2160, 160, 0, { 0, 0, 3840, 2160 });
        auto ordinary2k = SystemDisplay::DisplayInfo::FromHardware(
            L"\\\\?\\DISPLAY#XMI27B2#5&2222&0&UID256#{e6f07b5f}", L"\\\\.\\DISPLAY2", L"Redmi 2K",
            false, false, 2560, 1440, 144, 0, { 3840, 0, 6400, 1440 });

        // 场景 1：仅连接普通外接屏 + 存在一台物理断开但无线在线的已保存配置（192.168.1.50:5555）
        ScreenIpBinding::BindableProfile wirelessSaved;
        wirelessSaved.id = "mon-wireless";
        wirelessSaved.name = L"客厅 27U";
        wirelessSaved.linkedDisplayKey = L"\\\\?\\DISPLAY#XMI27B3#5&9999&0&UID4352#{e6f07b5f}";
        wirelessSaved.adbEnabled = true;
        wirelessSaved.adbAddress = "192.168.1.50:5555";

        auto r = ScreenIpBinding::ReconcileDiscoveredIps(
            { "192.168.1.50", "192.168.1.60", "192.168.1.70" },
            { ordinary2k },
            { wirelessSaved },
            {},
            {},
            nullptr,
            { "192.168.1.70:5555" });
        ExpectEqual(r.profiles.size(), size_t(1), "普通屏绝不自动创建新配置");
        ExpectEqual(r.unassignedIps.size(), size_t(1), "仅未归属的 .60 进待分配池；无线已保存的 .50 与 reservedIps 的 .70 均不得进入待分配池");
        ExpectEqual(r.unassignedIps[0], std::string("192.168.1.60:5555"));

        // 场景 2：BindIpToScreen / MoveOrSwapScreenBinding / UnbindScreenIp 对普通外接屏一律安全忽略
        auto bindOrd = ScreenIpBinding::BindIpToScreen(
            ordinary2k.stableKey, "192.168.1.60", { smart27u, ordinary2k }, {}, { "192.168.1.60:5555" });
        Expect(!bindOrd.changed, "拖入普通外接屏必须忽略");

        ScreenIpBinding::BindableProfile boundSmart;
        boundSmart.id = "mon-smart";
        boundSmart.linkedDisplayKey = smart27u.stableKey;
        boundSmart.adbEnabled = true;
        boundSmart.adbAddress = "192.168.1.10:5555";

        auto swapOrd = ScreenIpBinding::MoveOrSwapScreenBinding(
            smart27u.stableKey, ordinary2k.stableKey, { smart27u, ordinary2k }, { boundSmart });
        Expect(!swapOrd.changed, "向普通外接屏迁移/互换必须忽略");

        auto unbindOrd = ScreenIpBinding::UnbindScreenIp(
            ordinary2k.stableKey, { smart27u, ordinary2k }, { boundSmart });
        Expect(!unbindOrd.state.changed, "普通外接屏解绑必须忽略");
    });

    check("IsGdiFallbackDisplayKey & ShouldSuppressSyntheticExternalDisplay：瞬态 GDI 兜底外接屏抑制与真实通用屏放行", [] {
        // 1. IsGdiFallbackDisplayKey
        Expect(
            SystemDisplay::IsGdiFallbackDisplayKey(L"\\\\.\\DISPLAY2", L"\\\\.\\DISPLAY2"),
            "与 gdiDeviceName 相同的 \\\\.\\DISPLAY2 应判定为 GDI 兜底键");
        Expect(
            SystemDisplay::IsGdiFallbackDisplayKey(L"\\\\.\\display1", L""),
            "大小写不敏感的 \\\\.\\display1 前缀应判定为 GDI 兜底键");
        Expect(
            SystemDisplay::IsGdiFallbackDisplayKey(L"\\\\.\\DISPLAY3", L"\\\\.\\display3"),
            "大小写不敏感匹配 gdiDeviceName 应判定为 GDI 兜底键");
        Expect(
            !SystemDisplay::IsGdiFallbackDisplayKey(
                L"\\\\?\\DISPLAY#DELA1B2#5&123&0&UID256#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}",
                L"\\\\.\\DISPLAY2"),
            "带真实通用 EDID 的 PnP 路径绝不是 GDI 兜底键");
        Expect(
            !SystemDisplay::IsGdiFallbackDisplayKey(
                L"\\\\?\\DISPLAY#XMI27B3#5&123&0&UID256#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}",
                L"\\\\.\\DISPLAY1"),
            "带智能显示器 EDID 的 PnP 路径绝不是 GDI 兜底键");
        Expect(
            !SystemDisplay::IsGdiFallbackDisplayKey(L"", L""),
            "空 stableKey 不应判定为 GDI 兜底键");

        // 2. ShouldSuppressSyntheticExternalDisplay
        auto transientGdiFallback = SystemDisplay::DisplayInfo::FromHardware(
            L"\\\\.\\DISPLAY2", L"\\\\.\\DISPLAY2", L"",
            false, false, 3840, 2160, 60, 0, { 3840, 0, 7680, 2160 });
        Expect(transientGdiFallback.IsExternalDisplay(), "瞬态 GDI 兜底屏应满足 IsExternalDisplay");
        Expect(!transientGdiFallback.IsConfigurableSmartMonitor(), "瞬态 GDI 兜底屏无 EDID，不应识别为智能显示器");

        Expect(
            SystemDisplay::ShouldSuppressSyntheticExternalDisplay(transientGdiFallback, true, false),
            "存在未匹配智能显示器时，必须抑制瞬态 GDI 兜底外接屏合成");
        Expect(
            SystemDisplay::ShouldSuppressSyntheticExternalDisplay(transientGdiFallback, false, true),
            "处于 SoftReconnect 稳定宽限期时，必须抑制瞬态 GDI 兜底外接屏合成");
        Expect(
            SystemDisplay::ShouldSuppressSyntheticExternalDisplay(transientGdiFallback, true, true),
            "双重守卫激活时，必须抑制瞬态 GDI 兜底外接屏合成");
        Expect(
            !SystemDisplay::ShouldSuppressSyntheticExternalDisplay(transientGdiFallback, false, false),
            "无未匹配智能显示器且不在宽限期时，纯虚拟/GDI 兜底外接屏仍允许正常合成");

        auto realGenericExternal = SystemDisplay::DisplayInfo::FromHardware(
            L"\\\\?\\DISPLAY#DELA1B2#5&123&0&UID256#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}",
            L"\\\\.\\DISPLAY3", L"DELL U2723QE",
            false, false, 3840, 2160, 60, 0, { 3840, 0, 7680, 2160 });
        Expect(
            !SystemDisplay::ShouldSuppressSyntheticExternalDisplay(realGenericExternal, true, true),
            "带真实 EDID PnP 路径的通用外接屏永不抑制");

        auto smartMonitor = SystemDisplay::DisplayInfo::FromHardware(
            L"\\\\?\\DISPLAY#XMI27B3#5&123&0&UID256#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}",
            L"\\\\.\\DISPLAY1", L"Redmi G Pro 27U",
            false, true, 3840, 2160, 160, 0, { 0, 0, 3840, 2160 });
        Expect(
            SystemDisplay::ShouldSuppressSyntheticExternalDisplay(smartMonitor, false, false),
            "白名单智能显示器不应进入通用外接屏合成");

        auto builtinDisplay = SystemDisplay::DisplayInfo::FromHardware(
            L"\\\\.\\DISPLAY1", L"\\\\.\\DISPLAY1", L"\u5185\u7F6E\u663E\u793A\u5668",
            true, true, 2560, 1600, 120, 0, { 0, 0, 2560, 1600 });
        Expect(
            SystemDisplay::ShouldSuppressSyntheticExternalDisplay(builtinDisplay, false, false),
            "内置显示器不应进入通用外接屏合成");
    });

    check("CCD 三态可用性探针、非活动物理屏与诊断结构纯 C++20 契约", [] {
        // 1. TargetAvailabilityState 枚举值稳定契约
        ExpectEqual(static_cast<int>(SystemDisplay::TargetAvailabilityState::Available), 0, "Available == 0");
        ExpectEqual(static_cast<int>(SystemDisplay::TargetAvailabilityState::Unavailable), 1, "Unavailable == 1");
        ExpectEqual(static_cast<int>(SystemDisplay::TargetAvailabilityState::QueryFailed), 2, "QueryFailed == 2");

        // 2. TargetAvailabilityProbe 默认值与相等比较
        SystemDisplay::TargetAvailabilityProbe defaultProbe{};
        Expect(defaultProbe.state == SystemDisplay::TargetAvailabilityState::QueryFailed, "默认状态应为 QueryFailed");
        ExpectEqual(defaultProbe.lastStatus, int32_t(0), "默认 lastStatus 为 0");

        SystemDisplay::TargetAvailabilityProbe accessDenied{ SystemDisplay::TargetAvailabilityState::QueryFailed, 5 };
        SystemDisplay::TargetAvailabilityProbe accessDeniedCopy{ SystemDisplay::TargetAvailabilityState::QueryFailed, 5 };
        SystemDisplay::TargetAvailabilityProbe avail{ SystemDisplay::TargetAvailabilityState::Available, 0 };
        ExpectEqual(accessDenied, accessDeniedCopy, "相同探针应相等");
        Expect(!(accessDenied == avail), "不同探针不应相等");

        // 3. InactiveAvailableDisplay 默认值与相等比较
        SystemDisplay::InactiveAvailableDisplay emptyInactive{};
        Expect(emptyInactive.stableKey.empty(), "默认 stableKey 为空");
        Expect(emptyInactive.friendlyName.empty(), "默认 friendlyName 为空");
        Expect(!emptyInactive.isBuiltin && !emptyInactive.isSmartMonitor && !emptyInactive.activeInDatabase, "默认布尔字段均为 false");
        Expect(emptyInactive.transportFamily == SystemDisplay::DisplayTransportFamily::Unknown, "默认传输族为 Unknown");

        SystemDisplay::InactiveAvailableDisplay orphanDisplay{
            L"\\\\?\\DISPLAY#XMI27B3#5&1111&0&UID4352#{e6f07b5f}",
            L"Redmi G Pro 27U",
            false,
            true,
            SystemDisplay::DisplayTransportFamily::Hdmi,
            true,
        };
        SystemDisplay::InactiveAvailableDisplay orphanCopy = orphanDisplay;
        ExpectEqual(orphanDisplay, orphanCopy, "相同 InactiveAvailableDisplay 应相等");
        orphanCopy.activeInDatabase = false;
        Expect(!(orphanDisplay == orphanCopy), "activeInDatabase 不同应不等");

        // 4. CcdOperationDiagnostics 兼容既有 5 字段聚合初始化及新增 targetActiveAfter / queryStatus 字段
        SystemDisplay::CcdOperationDiagnostics legacyInit{ 12ULL, "db_current", 0, 1, 2 };
        ExpectEqual(legacyInit.elapsedMs, uint64_t(12));
        ExpectEqual(legacyInit.branch, std::string("db_current"));
        ExpectEqual(legacyInit.lastStatus, int32_t(0));
        ExpectEqual(legacyInit.activePathsBefore, size_t(1));
        ExpectEqual(legacyInit.activePathsAfter, size_t(2));
        Expect(!legacyInit.targetActiveAfter, "新增 targetActiveAfter 默认 false");
        ExpectEqual(legacyInit.queryStatus, int32_t(0), "新增 queryStatus 默认 0");

        SystemDisplay::CcdOperationDiagnostics fullDiag{ 25ULL, "db_targeted_merge", 0, 1, 2, true, 5 };
        Expect(fullDiag.targetActiveAfter, "targetActiveAfter 应可显式初始化为 true");
        ExpectEqual(fullDiag.queryStatus, int32_t(5), "queryStatus 应可携带 ERROR_ACCESS_DENIED (5)");
    });

    check("非 Windows 平台空桩可安全调用且零崩溃", [] {
#ifndef _WIN32
        Expect(SystemDisplay::EnumerateActiveDisplays().empty(), "非 Win32 枚举应返回空列表");
        Expect(!SystemDisplay::DisplayAtPoint(0, 0).has_value(), "非 Win32 DisplayAtPoint 应返回 nullopt");
        Expect(!SystemDisplay::DisplayAtCursor().has_value(), "非 Win32 DisplayAtCursor 应返回 nullopt");
        Expect(!SystemDisplay::GammaBlanker::Instance().Blank(L"\\\\.\\DISPLAY1"), "非 Win32 GammaBlanker::Blank 应返回 false");
        Expect(!SystemDisplay::GammaBlanker::Instance().Restore(L"\\\\.\\DISPLAY1"), "非 Win32 GammaBlanker::Restore 应返回 false");
        SystemDisplay::GammaBlanker::Instance().RestoreAll();
        Expect(!SystemDisplay::ApplyDisplayOrigins({ { L"\\\\.\\DISPLAY1", 0, 0 }, { L"\\\\.\\DISPLAY2", 1920, 0 } }),
            "非 Win32 ApplyDisplayOrigins 应返回 false");

        // QueryInactiveAvailableDisplays 非 Win32 桩
        bool queryOk = false;
        int32_t queryStatus = -1;
        auto inactive = SystemDisplay::QueryInactiveAvailableDisplays(&queryOk, &queryStatus);
        Expect(inactive.empty(), "非 Win32 QueryInactiveAvailableDisplays 应返回空列表");
        Expect(queryOk, "非 Win32 QueryInactiveAvailableDisplays outQuerySucceeded 应为 true");
        ExpectEqual(queryStatus, int32_t(0), "非 Win32 QueryInactiveAvailableDisplays outLastStatus 应为 0");
        Expect(SystemDisplay::QueryInactiveAvailableDisplays().empty(), "默认空参调用应安全返回空列表");

        // CcdSoftDisconnectManager 新增接口非 Win32 桩
        auto& mgr = SystemDisplay::CcdSoftDisconnectManager::Instance();
        ExpectEqual(mgr.TrackedCount(), size_t(0), "非 Win32 TrackedCount 应为 0");

        auto emptyProbe = mgr.ProbeTargetAvailability(L"   ");
        Expect(emptyProbe.state == SystemDisplay::TargetAvailabilityState::Unavailable, "空 key 探针应返回 Unavailable");
        ExpectEqual(emptyProbe.lastStatus, int32_t(87), "空 key 探针应返回 ERROR_INVALID_PARAMETER (87)");

        auto keyProbe = mgr.ProbeTargetAvailability(L"\\\\?\\DISPLAY#XMI27B3#5&1111#{guid}");
        Expect(keyProbe.state == SystemDisplay::TargetAvailabilityState::Unavailable, "非 Win32 ProbeTargetAvailability 与 IsTargetPhysicallyAvailable 保持一致");
        ExpectEqual(keyProbe.lastStatus, int32_t(0), "非 Win32 ProbeTargetAvailability lastStatus 应为 0");
        ExpectEqual(
            mgr.IsTargetPhysicallyAvailable(L"\\\\?\\DISPLAY#XMI27B3#5&1111#{guid}"),
            keyProbe.state == SystemDisplay::TargetAvailabilityState::Available,
            "IsTargetPhysicallyAvailable 必须是 ProbeTargetAvailability 的薄封装");

        Expect(!mgr.EnsureTargetActive(L"EDID_1"), "非 Win32 1 参 EnsureTargetActive 返回 false");
        SystemDisplay::CcdOperationDiagnostics diag{};
        diag.targetActiveAfter = true;
        diag.queryStatus = 5;
        Expect(!mgr.EnsureTargetActive(L"EDID_1", &diag), "非 Win32 2 参 EnsureTargetActive 返回 false");
        ExpectEqual(diag.branch, std::string("unsupported_platform"), "非 Win32 EnsureTargetActive 分支应为 unsupported_platform");
        Expect(!diag.targetActiveAfter, "非 Win32 EnsureTargetActive targetActiveAfter 应为 false");
        ExpectEqual(diag.queryStatus, int32_t(0), "非 Win32 EnsureTargetActive queryStatus 应复位为 0");
#endif
    });

    std::cout << "\n结果: " << (total - failed) << "/" << total << " 通过\n";
    return failed == 0 ? 0 : 1;
}
