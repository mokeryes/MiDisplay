#include "SystemDisplay.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <wingdi.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace SystemDisplay
{
    namespace
    {
        struct CcdTargetMeta
        {
            std::wstring friendlyName;
            std::wstring monitorDevicePath;
            bool isBuiltin{ false };
            DisplayTransportFamily transportFamily{ DisplayTransportFamily::Unknown };
            int refreshRateHz{ 0 };
            int rotationDegrees{ 0 };
            int sourceWidth{ 0 };
            int sourceHeight{ 0 };
        };

        bool IsBuiltinOutputTechnology(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY tech) noexcept
        {
            switch (tech)
            {
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL:
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED:
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED:
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS:
                return true;
            default:
                return false;
            }
        }

        DisplayTransportFamily TransportFamilyFromCcd(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY tech) noexcept
        {
            switch (tech)
            {
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI:
                return DisplayTransportFamily::Hdmi;
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL:
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EXTERNAL:
                return DisplayTransportFamily::Dp;
            default:
                return DisplayTransportFamily::Unknown;
            }
        }

        int RotationFromCcd(DISPLAYCONFIG_ROTATION rot) noexcept
        {
            switch (rot)
            {
            case DISPLAYCONFIG_ROTATION_ROTATE90: return 90;
            case DISPLAYCONFIG_ROTATION_ROTATE180: return 180;
            case DISPLAYCONFIG_ROTATION_ROTATE270: return 270;
            case DISPLAYCONFIG_ROTATION_IDENTITY:
            default:
                return 0;
            }
        }

        int RotationFromDevMode(DWORD orientation) noexcept
        {
            switch (orientation)
            {
            case DMDO_90: return 90;
            case DMDO_180: return 180;
            case DMDO_270: return 270;
            case DMDO_DEFAULT:
            default:
                return 0;
            }
        }

        std::unordered_map<std::wstring, CcdTargetMeta> QueryCcdMetadata()
        {
            std::unordered_map<std::wstring, CcdTargetMeta> metaByGdiName;

            std::vector<DISPLAYCONFIG_PATH_INFO> paths;
            std::vector<DISPLAYCONFIG_MODE_INFO> modes;

            LONG status = ERROR_SUCCESS;
            for (int attempt = 0; attempt < 4; ++attempt)
            {
                UINT32 pathCount = 0;
                UINT32 modeCount = 0;
                status = ::GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
                if (status != ERROR_SUCCESS || pathCount == 0)
                {
                    return metaByGdiName;
                }
                paths.resize(pathCount);
                modes.resize(modeCount);
                status = ::QueryDisplayConfig(
                    QDC_ONLY_ACTIVE_PATHS,
                    &pathCount,
                    paths.data(),
                    &modeCount,
                    modes.data(),
                    nullptr);
                if (status == ERROR_SUCCESS)
                {
                    paths.resize(pathCount);
                    modes.resize(modeCount);
                    break;
                }
                if (status != ERROR_INSUFFICIENT_BUFFER)
                {
                    return metaByGdiName;
                }
            }
            if (status != ERROR_SUCCESS)
            {
                return metaByGdiName;
            }

            for (auto const& path : paths)
            {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName{};
                sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                sourceName.header.size = sizeof(sourceName);
                sourceName.header.adapterId = path.sourceInfo.adapterId;
                sourceName.header.id = path.sourceInfo.id;

                if (::DisplayConfigGetDeviceInfo(&sourceName.header) != ERROR_SUCCESS)
                {
                    continue;
                }

                std::wstring gdiName(sourceName.viewGdiDeviceName);
                if (gdiName.empty()) continue;

                CcdTargetMeta meta;
                meta.isBuiltin = IsBuiltinOutputTechnology(path.targetInfo.outputTechnology);
                meta.transportFamily = TransportFamilyFromCcd(path.targetInfo.outputTechnology);
                meta.rotationDegrees = RotationFromCcd(path.targetInfo.rotation);

                if (path.targetInfo.refreshRate.Denominator != 0 && path.targetInfo.refreshRate.Numerator != 0)
                {
                    double hz = static_cast<double>(path.targetInfo.refreshRate.Numerator)
                        / static_cast<double>(path.targetInfo.refreshRate.Denominator);
                    if (std::isfinite(hz) && hz > 0.0)
                    {
                        meta.refreshRateHz = static_cast<int>(std::lround(hz));
                    }
                }

                if (path.sourceInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID
                    && path.sourceInfo.modeInfoIdx < modes.size())
                {
                    auto const& mode = modes[path.sourceInfo.modeInfoIdx];
                    if (mode.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
                    {
                        meta.sourceWidth = static_cast<int>(mode.sourceMode.width);
                        meta.sourceHeight = static_cast<int>(mode.sourceMode.height);
                    }
                }

                DISPLAYCONFIG_TARGET_DEVICE_NAME targetName{};
                targetName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
                targetName.header.size = sizeof(targetName);
                targetName.header.adapterId = path.targetInfo.adapterId;
                targetName.header.id = path.targetInfo.id;

                if (::DisplayConfigGetDeviceInfo(&targetName.header) == ERROR_SUCCESS)
                {
                    if (targetName.flags.friendlyNameFromEdid || targetName.monitorFriendlyDeviceName[0] != L'\0')
                    {
                        meta.friendlyName = targetName.monitorFriendlyDeviceName;
                    }
                    if (targetName.monitorDevicePath[0] != L'\0')
                    {
                        meta.monitorDevicePath = targetName.monitorDevicePath;
                    }
                    if (!meta.isBuiltin && IsBuiltinOutputTechnology(targetName.outputTechnology))
                    {
                        meta.isBuiltin = true;
                    }
                    if (meta.transportFamily == DisplayTransportFamily::Unknown)
                    {
                        meta.transportFamily = TransportFamilyFromCcd(targetName.outputTechnology);
                    }
                }

                // 同一 GDI 名称若存在克隆多目标，优先保留带 EDID 名称或外接信息的条目
                auto it = metaByGdiName.find(gdiName);
                if (it == metaByGdiName.end())
                {
                    metaByGdiName.emplace(std::move(gdiName), std::move(meta));
                }
                else
                {
                    auto& existing = it->second;
                    if (existing.friendlyName.empty() && !meta.friendlyName.empty())
                    {
                        existing.friendlyName = std::move(meta.friendlyName);
                    }
                    if (existing.monitorDevicePath.empty() && !meta.monitorDevicePath.empty())
                    {
                        existing.monitorDevicePath = std::move(meta.monitorDevicePath);
                    }
                    if (existing.transportFamily == DisplayTransportFamily::Unknown
                        && meta.transportFamily != DisplayTransportFamily::Unknown)
                    {
                        existing.transportFamily = meta.transportFamily;
                    }
                    if (existing.refreshRateHz <= 0 && meta.refreshRateHz > 0)
                    {
                        existing.refreshRateHz = meta.refreshRateHz;
                    }
                }
            }

            return metaByGdiName;
        }

        struct EnumContext
        {
            std::unordered_map<std::wstring, CcdTargetMeta> const* ccdMeta{ nullptr };
            std::vector<DisplayInfo>* out{ nullptr };
        };

        BOOL CALLBACK MonitorEnumProc(HMONITOR hMonitor, HDC, LPRECT, LPARAM lParam)
        {
            auto* ctx = reinterpret_cast<EnumContext*>(lParam);
            if (!ctx || !ctx->out) return FALSE;

            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (!::GetMonitorInfoW(hMonitor, &mi))
            {
                return TRUE;
            }

            DisplayInfo info;
            info.gdiDeviceName = mi.szDevice;
            info.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            info.bounds = Rect{ mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom };
            info.workArea = Rect{ mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom };
            info.pixelWidth = info.bounds.Width();
            info.pixelHeight = info.bounds.Height();

            if (ctx->ccdMeta)
            {
                auto it = ctx->ccdMeta->find(info.gdiDeviceName);
                if (it != ctx->ccdMeta->end())
                {
                    auto const& meta = it->second;
                    info.isBuiltin = meta.isBuiltin;
                    info.transportFamily = meta.transportFamily;
                    info.friendlyName = meta.friendlyName;
                    info.stableKey = meta.monitorDevicePath;
                    info.refreshRateHz = meta.refreshRateHz;
                    info.rotationDegrees = meta.rotationDegrees;
                    if (meta.sourceWidth > 0 && meta.sourceHeight > 0)
                    {
                        info.pixelWidth = meta.sourceWidth;
                        info.pixelHeight = meta.sourceHeight;
                    }
                }
            }

            // GDI DEVMODE 兜底刷新率与旋转角度
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (::EnumDisplaySettingsW(info.gdiDeviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm))
            {
                if (info.refreshRateHz <= 0 && dm.dmDisplayFrequency > 1)
                {
                    info.refreshRateHz = static_cast<int>(dm.dmDisplayFrequency);
                }
                if (info.rotationDegrees == 0 && (dm.dmFields & DM_DISPLAYORIENTATION) != 0)
                {
                    info.rotationDegrees = RotationFromDevMode(dm.dmDisplayOrientation);
                }
                if (info.pixelWidth <= 0 && dm.dmPelsWidth > 0)
                {
                    info.pixelWidth = static_cast<int>(dm.dmPelsWidth);
                }
                if (info.pixelHeight <= 0 && dm.dmPelsHeight > 0)
                {
                    info.pixelHeight = static_cast<int>(dm.dmPelsHeight);
                }
            }

            if (info.stableKey.empty())
            {
                info.stableKey = info.gdiDeviceName;
            }
            info.isSmartMonitor = !info.isBuiltin && SmartMonitorCatalog::IsSupportedSmartMonitor(info.stableKey);
            if (info.friendlyName.empty())
            {
                info.friendlyName = info.isBuiltin
                    ? std::wstring(L"\u5185\u7F6E\u663E\u793A\u5668") // 内置显示器
                    : info.gdiDeviceName;
            }

            ctx->out->push_back(std::move(info));
            return TRUE;
        }

        struct SavedGammaRamp
        {
            std::array<std::array<WORD, 256>, 3> data{};
        };

        std::mutex g_gammaMutex;
        std::unordered_map<std::wstring, SavedGammaRamp> g_savedRamps;
    } // namespace

    std::vector<DisplayInfo> EnumerateActiveDisplays()
    {
        auto ccdMeta = QueryCcdMetadata();
        std::vector<DisplayInfo> displays;
        EnumContext ctx{ &ccdMeta, &displays };
        ::EnumDisplayMonitors(nullptr, nullptr, &MonitorEnumProc, reinterpret_cast<LPARAM>(&ctx));

        PopulateSpatialTags(displays);
        std::sort(displays.begin(), displays.end(), CompareAllDisplayOrder);
        return displays;
    }

    std::optional<DisplayInfo> DisplayAtPoint(int screenX, int screenY)
    {
        auto displays = EnumerateActiveDisplays();
        POINT pt{ screenX, screenY };
        if (HMONITOR hMon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONULL))
        {
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(hMon, &mi))
            {
                std::wstring devName(mi.szDevice);
                for (auto const& d : displays)
                {
                    if (d.gdiDeviceName == devName)
                    {
                        return d;
                    }
                }
            }
        }
        return FindDisplayAtPoint(displays, screenX, screenY);
    }

    std::optional<DisplayInfo> DisplayAtCursor()
    {
        POINT pt{};
        if (!::GetCursorPos(&pt))
        {
            return std::nullopt;
        }
        return DisplayAtPoint(pt.x, pt.y);
    }

    GammaBlanker& GammaBlanker::Instance() noexcept
    {
        static GammaBlanker instance;
        return instance;
    }

    GammaBlanker::~GammaBlanker()
    {
        RestoreAll();
    }

    bool GammaBlanker::Blank(std::wstring const& gdiDeviceName)
    {
        if (gdiDeviceName.empty()) return false;

        std::lock_guard<std::mutex> lock(g_gammaMutex);
        HDC dc = ::CreateDCW(L"DISPLAY", gdiDeviceName.c_str(), nullptr, nullptr);
        if (!dc) return false;

        bool const alreadySaved = (g_savedRamps.find(gdiDeviceName) != g_savedRamps.end());
        SavedGammaRamp original{};
        if (!alreadySaved)
        {
            if (!::GetDeviceGammaRamp(dc, original.data.data()))
            {
                ::DeleteDC(dc);
                return false;
            }
        }

        std::array<std::array<WORD, 256>, 3> zeroRamp{};
        BOOL ok = ::SetDeviceGammaRamp(dc, zeroRamp.data());
        ::DeleteDC(dc);

        if (!ok) return false;

        if (!alreadySaved)
        {
            g_savedRamps.emplace(gdiDeviceName, original);
        }
        return true;
    }

    bool GammaBlanker::Restore(std::wstring const& gdiDeviceName)
    {
        if (gdiDeviceName.empty()) return false;

        std::lock_guard<std::mutex> lock(g_gammaMutex);
        auto it = g_savedRamps.find(gdiDeviceName);
        if (it == g_savedRamps.end()) return false;

        HDC dc = ::CreateDCW(L"DISPLAY", gdiDeviceName.c_str(), nullptr, nullptr);
        if (!dc)
        {
            g_savedRamps.erase(it);
            return false;
        }

        BOOL ok = ::SetDeviceGammaRamp(dc, it->second.data.data());
        ::DeleteDC(dc);
        g_savedRamps.erase(it);
        return ok != FALSE;
    }

    void GammaBlanker::RestoreAll()
    {
        std::unordered_map<std::wstring, SavedGammaRamp> toRestore;
        {
            std::lock_guard<std::mutex> lock(g_gammaMutex);
            toRestore.swap(g_savedRamps);
        }

        for (auto& [deviceName, ramp] : toRestore)
        {
            if (HDC dc = ::CreateDCW(L"DISPLAY", deviceName.c_str(), nullptr, nullptr))
            {
                ::SetDeviceGammaRamp(dc, ramp.data.data());
                ::DeleteDC(dc);
            }
        }
    }

    bool GammaBlanker::IsBlanked(std::wstring const& gdiDeviceName) const
    {
        std::lock_guard<std::mutex> lock(g_gammaMutex);
        return g_savedRamps.find(gdiDeviceName) != g_savedRamps.end();
    }
} // namespace SystemDisplay

#else

namespace SystemDisplay
{
    std::vector<DisplayInfo> EnumerateActiveDisplays()
    {
        return {};
    }

    std::optional<DisplayInfo> DisplayAtPoint(int /*screenX*/, int /*screenY*/)
    {
        return std::nullopt;
    }

    std::optional<DisplayInfo> DisplayAtCursor()
    {
        return std::nullopt;
    }

    GammaBlanker& GammaBlanker::Instance() noexcept
    {
        static GammaBlanker instance;
        return instance;
    }

    GammaBlanker::~GammaBlanker() = default;

    bool GammaBlanker::Blank(std::wstring const& /*gdiDeviceName*/)
    {
        return false;
    }

    bool GammaBlanker::Restore(std::wstring const& /*gdiDeviceName*/)
    {
        return false;
    }

    void GammaBlanker::RestoreAll()
    {
    }

    bool GammaBlanker::IsBlanked(std::wstring const& /*gdiDeviceName*/) const
    {
        return false;
    }
} // namespace SystemDisplay

#endif
