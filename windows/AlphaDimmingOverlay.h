#pragma once

// Tier 4：点击穿透全屏黑色 Alpha 遮罩调光（C++20 纯头文件，无需修改 MonitorSwitch.vcxproj）。
// - 非 Win32 平台提供纯 C++20 策略引擎 AlphaDimmingPolicy 与跨平台状态跟踪，可直接单元测试；
// - 触发条件：HDR 开启（advancedColorEnabled == true）、SetDeviceGammaRamp 返回 FALSE、或 DisplayLink/虚拟屏；
// - 滑块调光上限严格限制 alpha <= 0.88（BYTE alphaByte <= 224），防止误拖全黑锁死；
// - 长按软熄屏置 alpha = 1.0（alphaByte = 255）；
// - Win32 平台提供 DisplayConfigGetDeviceInfo(DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO) HDR 探测
//   与每屏独立 WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE 遮罩窗管理。

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wingdi.h>
#endif

namespace AlphaDimmingOverlay
{
    inline constexpr double kMaxSliderAlpha = 0.88;
    inline constexpr uint8_t kMaxSliderAlphaByte = 224; // floor(0.88 * 255) = 224 (224/255 = 0.8784 <= 0.88)
    inline constexpr double kSoftBlankAlpha = 1.0;
    inline constexpr uint8_t kSoftBlankAlphaByte = 255;

    struct AlphaDimmingTriggerContext
    {
        bool advancedColorEnabled{ false };   // HDR 开启
        bool gammaRampFailed{ false };        // SetDeviceGammaRamp 返回 FALSE
        bool isDisplayLinkOrVirtual{ false }; // DisplayLink / 虚拟显示驱动
        bool forceAlphaOverlay{ false };      // 显式强制启用 Tier 4
    };

    enum class AlphaDimmingTriggerReason : int
    {
        None = 0,
        HdrAdvancedColor = 1,
        GammaRampFailed = 2,
        DisplayLinkOrVirtual = 3,
        Forced = 4,
    };

    // 纯 C++20 Tier 4 策略接口（跨平台可单测）
    struct AlphaDimmingPolicy
    {
        static constexpr AlphaDimmingTriggerReason EvaluateTriggerReason(
            AlphaDimmingTriggerContext const& ctx) noexcept
        {
            if (ctx.forceAlphaOverlay) return AlphaDimmingTriggerReason::Forced;
            if (ctx.advancedColorEnabled) return AlphaDimmingTriggerReason::HdrAdvancedColor;
            if (ctx.gammaRampFailed) return AlphaDimmingTriggerReason::GammaRampFailed;
            if (ctx.isDisplayLinkOrVirtual) return AlphaDimmingTriggerReason::DisplayLinkOrVirtual;
            return AlphaDimmingTriggerReason::None;
        }

        static constexpr bool ShouldEnableTier4(AlphaDimmingTriggerContext const& ctx) noexcept
        {
            return EvaluateTriggerReason(ctx) != AlphaDimmingTriggerReason::None;
        }

        // 识别 DisplayLink / Indirect Display / 常见虚拟显示适配器名称（大小写不敏感）
        static inline bool IsDisplayLinkOrVirtualAdapter(std::wstring_view adapterOrDeviceName) noexcept
        {
            if (adapterOrDeviceName.empty()) return false;

            std::wstring lower;
            lower.reserve(adapterOrDeviceName.size());
            for (wchar_t ch : adapterOrDeviceName)
            {
                lower.push_back((ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch);
            }

            static constexpr std::wstring_view kKeywords[] = {
                L"displaylink",
                L"indirect display",
                L"idd",
                L"virtual display",
                L"parsec",
                L"spacedesk",
                L"rdpdd",
                L"microsoft basic display",
                L"vdd",
            };
            for (auto kw : kKeywords)
            {
                if (lower.find(kw) != std::wstring::npos)
                {
                    return true;
                }
            }
            return false;
        }

        // 计算遮罩不透明度 [0.0, 1.0]：
        // - softBlanked == true -> 严格 1.0（纯黑软熄屏）
        // - brightnessPercent >= 100 -> 0.0（全透明，可隐藏遮罩）
        // - 0 <= brightnessPercent < 100 -> 严格 <= 0.88（0% 滑块仍保留最低可见度，防全黑锁死）
        static inline double ComputeOverlayAlpha(int brightnessPercent, bool softBlanked) noexcept
        {
            if (softBlanked)
            {
                return kSoftBlankAlpha;
            }
            int const clamped = std::clamp(brightnessPercent, 0, 100);
            if (clamped >= 100)
            {
                return 0.0;
            }
            double const dimFraction = static_cast<double>(100 - clamped) / 100.0;
            return std::clamp(dimFraction * kMaxSliderAlpha, 0.0, kMaxSliderAlpha);
        }

        // 计算 Win32 SetLayeredWindowAttributes 所需 BYTE alpha：
        // - softBlanked == true -> 255
        // - 滑块调光 -> 严格 <= 224
        static inline uint8_t ComputeOverlayAlphaByte(int brightnessPercent, bool softBlanked) noexcept
        {
            if (softBlanked)
            {
                return kSoftBlankAlphaByte;
            }
            int const clamped = std::clamp(brightnessPercent, 0, 100);
            if (clamped >= 100)
            {
                return 0;
            }
            double const alpha = ComputeOverlayAlpha(clamped, false);
            long const rounded = static_cast<long>(std::lround(alpha * 255.0));
            return static_cast<uint8_t>(std::clamp<long>(rounded, 0L, static_cast<long>(kMaxSliderAlphaByte)));
        }

        static inline bool ShouldShowOverlay(int brightnessPercent, bool softBlanked) noexcept
        {
            return ComputeOverlayAlphaByte(brightnessPercent, softBlanked) > 0u;
        }
    };

#ifdef _WIN32
    namespace Detail
    {
        inline wchar_t ToAsciiUpper(wchar_t ch) noexcept
        {
            return (ch >= L'a' && ch <= L'z') ? static_cast<wchar_t>(ch - L'a' + L'A') : ch;
        }

        inline bool EqualsAsciiIgnoreCase(std::wstring_view lhs, std::wstring_view rhs) noexcept
        {
            if (lhs.size() != rhs.size()) return false;
            for (size_t i = 0; i < lhs.size(); ++i)
            {
                if (ToAsciiUpper(lhs[i]) != ToAsciiUpper(rhs[i])) return false;
            }
            return true;
        }

        struct FindRectCtx
        {
            std::wstring targetGdiName;
            bool found{ false };
            RECT rect{};
        };

        inline BOOL CALLBACK FindMonitorRectProc(HMONITOR hMon, HDC, LPRECT, LPARAM lParam) noexcept
        {
            auto* ctx = reinterpret_cast<FindRectCtx*>(lParam);
            if (!ctx) return FALSE;
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(hMon, &mi)
                && EqualsAsciiIgnoreCase(mi.szDevice, ctx->targetGdiName))
            {
                ctx->found = true;
                ctx->rect = mi.rcMonitor;
                return FALSE;
            }
            return TRUE;
        }

        inline bool FindMonitorBoundsByGdiName(std::wstring const& gdiDeviceName, RECT& outRect) noexcept
        {
            if (gdiDeviceName.empty()) return false;
            FindRectCtx ctx{ gdiDeviceName, false, {} };
            ::EnumDisplayMonitors(nullptr, nullptr, &FindMonitorRectProc, reinterpret_cast<LPARAM>(&ctx));
            if (ctx.found)
            {
                outRect = ctx.rect;
                return true;
            }
            return false;
        }

        inline LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept
        {
            switch (msg)
            {
            case WM_NCHITTEST:
                return HTTRANSPARENT;
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;
            case WM_ERASEBKGND:
            {
                HDC hdc = reinterpret_cast<HDC>(wParam);
                RECT rc{};
                ::GetClientRect(hwnd, &rc);
                ::FillRect(hdc, &rc, static_cast<HBRUSH>(::GetStockObject(BLACK_BRUSH)));
                return 1;
            }
            case WM_PAINT:
            {
                PAINTSTRUCT ps{};
                HDC hdc = ::BeginPaint(hwnd, &ps);
                ::FillRect(hdc, &ps.rcPaint, static_cast<HBRUSH>(::GetStockObject(BLACK_BRUSH)));
                ::EndPaint(hwnd, &ps);
                return 0;
            }
            default:
                return ::DefWindowProcW(hwnd, msg, wParam, lParam);
            }
        }

        inline wchar_t const* EnsureOverlayWindowClassRegistered() noexcept
        {
            static constexpr wchar_t kClassName[] = L"MiDisplayAlphaDimmingOverlayWnd";
            static bool s_registered = false;
            if (!s_registered)
            {
                WNDCLASSEXW wc{};
                wc.cbSize = sizeof(wc);
                wc.lpfnWndProc = &OverlayWndProc;
                wc.hInstance = ::GetModuleHandleW(nullptr);
                wc.hbrBackground = static_cast<HBRUSH>(::GetStockObject(BLACK_BRUSH));
                wc.lpszClassName = kClassName;
                if (::RegisterClassExW(&wc) != 0 || ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS)
                {
                    s_registered = true;
                }
            }
            return s_registered ? kClassName : nullptr;
        }
    } // namespace Detail

    // 通过 DisplayConfigGetDeviceInfo(DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO) 检测目标屏是否开启 HDR
    inline bool QueryDisplayAdvancedColorEnabled(std::wstring const& gdiDeviceName) noexcept
    {
#ifdef DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO
        if (gdiDeviceName.empty()) return false;
        try
        {
            std::vector<DISPLAYCONFIG_PATH_INFO> paths;
            std::vector<DISPLAYCONFIG_MODE_INFO> modes;
            LONG status = ERROR_SUCCESS;
            for (int attempt = 0; attempt < 4; ++attempt)
            {
                UINT32 pathCount = 0;
                UINT32 modeCount = 0;
                status = ::GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
                if (status != ERROR_SUCCESS || pathCount == 0) return false;

                paths.resize(pathCount);
                modes.resize(modeCount);
                status = ::QueryDisplayConfig(
                    QDC_ONLY_ACTIVE_PATHS,
                    &pathCount,
                    paths.data(),
                    &modeCount,
                    modes.empty() ? nullptr : modes.data(),
                    nullptr);
                if (status == ERROR_SUCCESS)
                {
                    paths.resize(pathCount);
                    break;
                }
                if (status != ERROR_INSUFFICIENT_BUFFER) return false;
            }
            if (status != ERROR_SUCCESS) return false;

            for (auto const& path : paths)
            {
                if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;

                DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName{};
                srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                srcName.header.size = sizeof(srcName);
                srcName.header.adapterId = path.sourceInfo.adapterId;
                srcName.header.id = path.sourceInfo.id;
                if (::DisplayConfigGetDeviceInfo(&srcName.header) != ERROR_SUCCESS) continue;
                if (!Detail::EqualsAsciiIgnoreCase(srcName.viewGdiDeviceName, gdiDeviceName)) continue;

                DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO colorInfo{};
                colorInfo.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
                colorInfo.header.size = sizeof(colorInfo);
                colorInfo.header.adapterId = path.targetInfo.adapterId;
                colorInfo.header.id = path.targetInfo.id;
                if (::DisplayConfigGetDeviceInfo(&colorInfo.header) == ERROR_SUCCESS)
                {
                    if (colorInfo.advancedColorEnabled != 0)
                    {
                        return true;
                    }
                }
            }
        }
        catch (...)
        {
        }
#else
        (void)gdiDeviceName;
#endif
        return false;
    }
#else
    inline bool QueryDisplayAdvancedColorEnabled(std::wstring const& /*gdiDeviceName*/) noexcept
    {
        return false;
    }
#endif

    // 每屏独立点击穿透黑色 Alpha 遮罩管理器
    class OverlayManager
    {
    public:
        static OverlayManager& Instance() noexcept
        {
            static OverlayManager instance;
            return instance;
        }

        OverlayManager() = default;
        ~OverlayManager()
        {
            DestroyAll();
        }

        OverlayManager(OverlayManager const&) = delete;
        OverlayManager& operator=(OverlayManager const&) = delete;

        bool SetBrightness(std::wstring const& gdiDeviceName, int brightnessPercent)
        {
            if (gdiDeviceName.empty()) return false;
            int const clamped = std::clamp(brightnessPercent, 0, 100);
            uint8_t const alphaByte = AlphaDimmingPolicy::ComputeOverlayAlphaByte(clamped, /*softBlanked=*/false);
            if (alphaByte == 0)
            {
                Restore(gdiDeviceName);
                return true;
            }
            return ApplyOverlayState(gdiDeviceName, clamped, /*blanked=*/false, alphaByte);
        }

        bool Blank(std::wstring const& gdiDeviceName)
        {
            if (gdiDeviceName.empty()) return false;
            return ApplyOverlayState(
                gdiDeviceName,
                0,
                /*blanked=*/true,
                AlphaDimmingPolicy::ComputeOverlayAlphaByte(0, /*softBlanked=*/true));
        }

        bool Restore(std::wstring const& gdiDeviceName)
        {
            if (gdiDeviceName.empty()) return false;
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_overlays.find(gdiDeviceName);
            if (it == m_overlays.end()) return false;
#ifdef _WIN32
            if (it->second.hwnd && ::IsWindow(it->second.hwnd))
            {
                ::ShowWindow(it->second.hwnd, SW_HIDE);
                ::DestroyWindow(it->second.hwnd);
            }
#endif
            m_overlays.erase(it);
            return true;
        }

        void RestoreAll()
        {
            DestroyAll();
        }

        void DestroyAll()
        {
            std::unordered_map<std::wstring, ScreenOverlayState> toDestroy;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                toDestroy.swap(m_overlays);
            }
#ifdef _WIN32
            for (auto& [_, st] : toDestroy)
            {
                if (st.hwnd && ::IsWindow(st.hwnd))
                {
                    ::ShowWindow(st.hwnd, SW_HIDE);
                    ::DestroyWindow(st.hwnd);
                }
            }
#endif
        }

        bool UpdateMonitorBounds(std::wstring const& gdiDeviceName)
        {
            if (gdiDeviceName.empty()) return false;
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_overlays.find(gdiDeviceName);
            if (it == m_overlays.end()) return false;
#ifdef _WIN32
            RECT rc{};
            if (!Detail::FindMonitorBoundsByGdiName(gdiDeviceName, rc)) return false;
            if (it->second.hwnd && ::IsWindow(it->second.hwnd))
            {
                ::SetWindowPos(
                    it->second.hwnd,
                    HWND_TOPMOST,
                    rc.left,
                    rc.top,
                    rc.right - rc.left,
                    rc.bottom - rc.top,
                    SWP_NOACTIVATE | SWP_SHOWWINDOW);
                return true;
            }
            return false;
#else
            return true;
#endif
        }

        bool IsActive(std::wstring const& gdiDeviceName) const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_overlays.find(gdiDeviceName);
            return it != m_overlays.end() && it->second.alphaByte > 0;
        }

        bool IsBlanked(std::wstring const& gdiDeviceName) const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_overlays.find(gdiDeviceName);
            return it != m_overlays.end() && it->second.blanked;
        }

        uint8_t CurrentAlphaByte(std::wstring const& gdiDeviceName) const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_overlays.find(gdiDeviceName);
            return it != m_overlays.end() ? it->second.alphaByte : 0u;
        }

        int CurrentBrightness(std::wstring const& gdiDeviceName) const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_overlays.find(gdiDeviceName);
            if (it == m_overlays.end()) return 100;
            return it->second.blanked ? 0 : it->second.brightnessPercent;
        }

    private:
        struct ScreenOverlayState
        {
#ifdef _WIN32
            HWND hwnd{ nullptr };
#endif
            int brightnessPercent{ 100 };
            bool blanked{ false };
            uint8_t alphaByte{ 0 };
        };

        bool ApplyOverlayState(
            std::wstring const& gdiDeviceName,
            int brightnessPercent,
            bool blanked,
            uint8_t alphaByte)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_overlays.find(gdiDeviceName);
            ScreenOverlayState nextState = (it != m_overlays.end()) ? it->second : ScreenOverlayState{};
#ifdef _WIN32
            RECT rc{};
            if (!Detail::FindMonitorBoundsByGdiName(gdiDeviceName, rc))
            {
                return false;
            }
            bool createdNow = false;
            if (!nextState.hwnd || !::IsWindow(nextState.hwnd))
            {
                wchar_t const* cls = Detail::EnsureOverlayWindowClassRegistered();
                if (!cls) return false;

                DWORD const exStyle = WS_EX_LAYERED
                    | WS_EX_TRANSPARENT
                    | WS_EX_TOPMOST
                    | WS_EX_TOOLWINDOW
                    | WS_EX_NOACTIVATE;
                nextState.hwnd = ::CreateWindowExW(
                    exStyle,
                    cls,
                    L"",
                    WS_POPUP,
                    rc.left,
                    rc.top,
                    rc.right - rc.left,
                    rc.bottom - rc.top,
                    nullptr,
                    nullptr,
                    ::GetModuleHandleW(nullptr),
                    nullptr);
                if (!nextState.hwnd) return false;
                createdNow = true;
            }

            if (!::SetLayeredWindowAttributes(nextState.hwnd, 0, static_cast<BYTE>(alphaByte), LWA_ALPHA))
            {
                if (createdNow)
                {
                    ::DestroyWindow(nextState.hwnd);
                }
                return false;
            }
            ::SetWindowPos(
                nextState.hwnd,
                HWND_TOPMOST,
                rc.left,
                rc.top,
                rc.right - rc.left,
                rc.bottom - rc.top,
                SWP_NOACTIVATE | SWP_SHOWWINDOW);
#endif
            nextState.brightnessPercent = brightnessPercent;
            nextState.blanked = blanked;
            nextState.alphaByte = alphaByte;
            m_overlays[gdiDeviceName] = nextState;
            return true;
        }

        mutable std::mutex m_mutex;
        std::unordered_map<std::wstring, ScreenOverlayState> m_overlays;
    };
} // namespace AlphaDimmingOverlay
