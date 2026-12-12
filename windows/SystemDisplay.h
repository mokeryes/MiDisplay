#pragma once

// 跨平台物理显示器拓扑数据模型、空间方位标签、三级智能匹配引擎与 Gamma 消隐接口。
// 头文件零 Win32 依赖，可在 macOS (clang++ -std=c++20) 与 Windows (MSVC) 上直接编译和单元测试。

#include <algorithm>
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
    } // namespace Detail

    struct DisplayInfo
    {
        std::wstring stableKey;      // EDID monitorDevicePath 或 GDI deviceName 兜底
        std::wstring gdiDeviceName;  // 如 L"\\\\.\\DISPLAY1"
        std::wstring friendlyName;   // 如 L"Redmi G Pro 27U" 或 L"内置显示器"
        bool isBuiltin{ false };
        bool isPrimary{ false };
        int pixelWidth{ 0 };
        int pixelHeight{ 0 };
        int refreshRateHz{ 0 };
        int rotationDegrees{ 0 };    // 0, 90, 180, 270
        Rect bounds{};
        Rect workArea{};
        std::wstring spatialTag;     // L"左屏" / L"右屏" / L"上屏" / L"下屏" / L"中屏" / L""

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

        // 三级智能匹配：
        // 1. 显式 linkedDisplayKey 精确命中在线外接屏；
        // 2. 名称中含唯一刷新率且与唯一未占用外接屏的 refreshRateHz 匹配；
        // 3. 按确定性顺序（主屏优先 → 左/上坐标升序 → stableKey 字典序）一对一分配给剩余外接屏
        //    （未显式绑定配置优先，其次对离线/未知 linkedDisplayKey 配置进行兜底回退）。
        // 内置笔记本屏永远排除在映射之外。
        static Mapping Resolve(
            std::vector<DisplayInfo> const& displays,
            std::vector<MonitorIdentityEntry> const& monitors)
        {
            std::vector<DisplayInfo const*> externalDisplays;
            externalDisplays.reserve(displays.size());
            std::unordered_set<std::wstring> externalKeySet;
            for (auto const& d : displays)
            {
                if (!d.isBuiltin && !d.stableKey.empty())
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

            // 第一优先级：显式 linkedDisplayKey 精确命中在线外接屏幕
            for (auto const& m : monitors)
            {
                if (m.monitorId.empty() || m.linkedDisplayKey.empty()) continue;
                if (claimedMonitorIds.contains(m.monitorId)) continue;
                if (claimedDisplayKeys.contains(m.linkedDisplayKey)) continue;
                if (!externalKeySet.contains(m.linkedDisplayKey)) continue;
                bind(m.linkedDisplayKey, m.monitorId);
            }

            // 收集未显式绑定配置与离线/未知 key 配置
            std::vector<MonitorIdentityEntry const*> unlinkedMonitors;
            std::vector<MonitorIdentityEntry const*> staleKeyMonitors;
            for (auto const& m : monitors)
            {
                if (m.monitorId.empty() || claimedMonitorIds.contains(m.monitorId)) continue;
                if (m.linkedDisplayKey.empty())
                {
                    unlinkedMonitors.push_back(&m);
                }
                else
                {
                    staleKeyMonitors.push_back(&m);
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

            // 第二优先级：名称刷新率智能配对（先未绑定配置，再离线/未知 key 配置）
            runHzMatching(unlinkedMonitors);
            runHzMatching(staleKeyMonitors);

            // 第三优先级：确定性顺序一对一分配剩余外接屏幕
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
            for (auto const* m : staleKeyMonitors)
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
            if (display.isBuiltin) return fallback;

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

        // 计算两台已映射外接屏互换后的显式 linkedDisplayKey 字典 [monitorId -> newDisplayKey]
        static std::optional<std::unordered_map<std::string, std::wstring>> SwapBindings(
            std::vector<DisplayInfo> const& displays,
            std::vector<MonitorIdentityEntry> const& monitors)
        {
            std::vector<DisplayInfo const*> externalDisplays;
            for (auto const& d : displays)
            {
                if (!d.isBuiltin && !d.stableKey.empty())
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

        // 根据鼠标所在屏幕 stableKey 决定快捷键目标显示器 ID（内置屏或目标离线返回 nullopt）
        static std::optional<std::string> ResolveMonitorAtDisplay(
            std::wstring const& displayKey,
            std::vector<DisplayInfo> const& displays,
            std::vector<MonitorIdentityEntry> const& monitors)
        {
            for (auto const& d : displays)
            {
                if (d.stableKey == displayKey && d.isBuiltin)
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

    // 平台实现接口（Windows 使用 QueryDisplayConfig + EnumDisplayMonitors，非 Windows 提供安全空桩）
    std::vector<DisplayInfo> EnumerateActiveDisplays();
    std::optional<DisplayInfo> DisplayAtPoint(int screenX, int screenY);
    std::optional<DisplayInfo> DisplayAtCursor();

    // Gamma 纯黑消隐与可靠还原器（配合硬件背光 0 实现不断开拓扑的软熄屏）
    class GammaBlanker
    {
    public:
        static GammaBlanker& Instance() noexcept;

        bool Blank(std::wstring const& gdiDeviceName);
        bool Restore(std::wstring const& gdiDeviceName);
        void RestoreAll();
        bool IsBlanked(std::wstring const& gdiDeviceName) const;

        // 便捷别名
        bool BlankDisplay(std::wstring const& gdiDeviceName) { return Blank(gdiDeviceName); }
        bool RestoreDisplay(std::wstring const& gdiDeviceName) { return Restore(gdiDeviceName); }

    private:
        GammaBlanker() = default;
        ~GammaBlanker();
        GammaBlanker(GammaBlanker const&) = delete;
        GammaBlanker& operator=(GammaBlanker const&) = delete;
    };
} // namespace SystemDisplay
