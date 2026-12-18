#pragma once

// Tier 0：笔记本内置屏幕硬件亮度控制（C++20 纯头文件，无需修改 MonitorSwitch.vcxproj）。
// - 非 Win32 平台提供纯 C++20 亮度归一化/离散档位对齐与 WMI -> IOCTL 错误回退状态机，可直接单元测试；
// - Win32 平台通过 COM WMI (ROOT\WMI: WmiMonitorBrightness / WmiMonitorBrightnessMethods::WmiSetBrightness)
//   控制笔记本内屏，内联定义 CLSID_WbemLocator / IID_IWbemLocator 避免依赖 wbemuuid.lib；
//   WMI 失败时自动回退至 \\.\LCD 的 DeviceIoControl (IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS)。

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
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
#include <objbase.h>
#include <oleauto.h>
#include <wbemidl.h>
#ifdef _MSC_VER
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#endif
#include <winioctl.h>
#endif

namespace WmiBuiltinBrightness
{
    enum class BuiltinBrightnessBackend : int
    {
        Wmi = 0,
        LcdIoctl = 1,
        Unavailable = 2,
    };

    struct BuiltinBrightnessReading
    {
        int percent{ 100 };
        uint8_t rawLevel{ 100 };
        std::vector<uint8_t> supportedLevels;
        BuiltinBrightnessBackend backend{ BuiltinBrightnessBackend::Wmi };

        bool operator==(BuiltinBrightnessReading const&) const = default;
    };

    // 将笔记本内屏原始亮度档位（0..100 或厂商自定义离散档位集合）归一化为 0..100 百分比
    inline int NormalizeLevelToPercent(
        uint8_t rawLevel,
        std::vector<uint8_t> const& supportedLevels = {}) noexcept
    {
        if (supportedLevels.empty())
        {
            return std::clamp(static_cast<int>(rawLevel), 0, 100);
        }

        auto [minIt, maxIt] = std::minmax_element(supportedLevels.begin(), supportedLevels.end());
        uint8_t const minLvl = *minIt;
        uint8_t const maxLvl = *maxIt;
        if (maxLvl <= minLvl)
        {
            return std::clamp(static_cast<int>(rawLevel), 0, 100);
        }

        uint8_t const clampedRaw = std::clamp(rawLevel, minLvl, maxLvl);
        double const scaled =
            (static_cast<double>(clampedRaw - minLvl) * 100.0) / static_cast<double>(maxLvl - minLvl);
        return std::clamp(static_cast<int>(std::lround(scaled)), 0, 100);
    }

    // 将 0..100 百分比反归一化为内屏硬件档位；若存在离散支持档位表，则吸附至最接近的合法档位
    inline uint8_t DenormalizePercentToLevel(
        int percent,
        std::vector<uint8_t> const& supportedLevels = {}) noexcept
    {
        int const clamped = std::clamp(percent, 0, 100);
        if (supportedLevels.empty())
        {
            return static_cast<uint8_t>(clamped);
        }

        auto [minIt, maxIt] = std::minmax_element(supportedLevels.begin(), supportedLevels.end());
        uint8_t const minLvl = *minIt;
        uint8_t const maxLvl = *maxIt;
        if (maxLvl <= minLvl)
        {
            return minLvl;
        }

        double const target =
            static_cast<double>(minLvl)
            + (static_cast<double>(clamped) * static_cast<double>(maxLvl - minLvl)) / 100.0;

        uint8_t bestLevel = supportedLevels.front();
        double bestDist = std::abs(static_cast<double>(bestLevel) - target);
        for (uint8_t lvl : supportedLevels)
        {
            double const dist = std::abs(static_cast<double>(lvl) - target);
            if (dist < bestDist || (dist == bestDist && lvl < bestLevel))
            {
                bestDist = dist;
                bestLevel = lvl;
            }
        }
        return bestLevel;
    }

    // 纯 C++20 WMI -> \\.\LCD IOCTL 错误回退状态机（跨平台可单测）
    class WmiBrightnessFallbackPolicy
    {
    public:
        explicit WmiBrightnessFallbackPolicy(
            int wmiFailureThreshold = 2,
            int ioctlFailureThreshold = 2) noexcept
            : m_wmiFailureThreshold(std::max(1, wmiFailureThreshold))
            , m_ioctlFailureThreshold(std::max(1, ioctlFailureThreshold))
        {
        }

        BuiltinBrightnessBackend ActiveBackend() const noexcept
        {
            return m_activeBackend;
        }

        int ConsecutiveWmiFailures() const noexcept
        {
            return m_consecutiveWmiFailures;
        }

        int ConsecutiveIoctlFailures() const noexcept
        {
            return m_consecutiveIoctlFailures;
        }

        bool ShouldTryWmi() const noexcept
        {
            return m_activeBackend == BuiltinBrightnessBackend::Wmi;
        }

        bool ShouldTryIoctlFallback() const noexcept
        {
            return m_activeBackend != BuiltinBrightnessBackend::Unavailable;
        }

        bool IsUnavailable() const noexcept
        {
            return m_activeBackend == BuiltinBrightnessBackend::Unavailable;
        }

        void RecordWmiSuccess() noexcept
        {
            m_consecutiveWmiFailures = 0;
            m_consecutiveIoctlFailures = 0;
            m_activeBackend = BuiltinBrightnessBackend::Wmi;
        }

        void RecordWmiFailure() noexcept
        {
            ++m_consecutiveWmiFailures;
            if (m_activeBackend == BuiltinBrightnessBackend::Wmi
                && m_consecutiveWmiFailures >= m_wmiFailureThreshold)
            {
                m_activeBackend = BuiltinBrightnessBackend::LcdIoctl;
            }
        }

        void RecordIoctlSuccess() noexcept
        {
            m_consecutiveIoctlFailures = 0;
            if (m_activeBackend != BuiltinBrightnessBackend::Wmi)
            {
                m_activeBackend = BuiltinBrightnessBackend::LcdIoctl;
            }
        }

        void RecordIoctlFailure() noexcept
        {
            ++m_consecutiveIoctlFailures;
            if (m_consecutiveWmiFailures >= m_wmiFailureThreshold
                && m_consecutiveIoctlFailures >= m_ioctlFailureThreshold)
            {
                m_activeBackend = BuiltinBrightnessBackend::Unavailable;
            }
        }

        void Reset() noexcept
        {
            m_activeBackend = BuiltinBrightnessBackend::Wmi;
            m_consecutiveWmiFailures = 0;
            m_consecutiveIoctlFailures = 0;
        }

        // 执行一次写操作（先尝试 WMI，失败即刻回退 IOCTL，并按阈值推进状态机）
        template <typename WmiFn, typename IoctlFn>
        bool ExecuteWrite(WmiFn&& wmiWrite, IoctlFn&& ioctlWrite, BuiltinBrightnessBackend* outUsed = nullptr)
        {
            if (m_activeBackend == BuiltinBrightnessBackend::Unavailable)
            {
                if (outUsed) *outUsed = BuiltinBrightnessBackend::Unavailable;
                return false;
            }

            if (ShouldTryWmi())
            {
                if (wmiWrite())
                {
                    RecordWmiSuccess();
                    if (outUsed) *outUsed = BuiltinBrightnessBackend::Wmi;
                    return true;
                }
                RecordWmiFailure();
            }

            if (ShouldTryIoctlFallback())
            {
                if (ioctlWrite())
                {
                    RecordIoctlSuccess();
                    if (outUsed) *outUsed = BuiltinBrightnessBackend::LcdIoctl;
                    return true;
                }
                RecordIoctlFailure();
            }

            if (outUsed) *outUsed = m_activeBackend;
            return false;
        }

        // 执行一次读操作（先尝试 WMI，失败即刻回退 IOCTL，并按阈值推进状态机）
        template <typename WmiFn, typename IoctlFn>
        std::optional<BuiltinBrightnessReading> ExecuteRead(WmiFn&& wmiRead, IoctlFn&& ioctlRead)
        {
            if (m_activeBackend == BuiltinBrightnessBackend::Unavailable)
            {
                return std::nullopt;
            }

            if (ShouldTryWmi())
            {
                if (auto reading = wmiRead())
                {
                    RecordWmiSuccess();
                    reading->backend = BuiltinBrightnessBackend::Wmi;
                    return reading;
                }
                RecordWmiFailure();
            }

            if (ShouldTryIoctlFallback())
            {
                if (auto reading = ioctlRead())
                {
                    RecordIoctlSuccess();
                    reading->backend = BuiltinBrightnessBackend::LcdIoctl;
                    return reading;
                }
                RecordIoctlFailure();
            }

            return std::nullopt;
        }

    private:
        int m_wmiFailureThreshold{ 2 };
        int m_ioctlFailureThreshold{ 2 };
        int m_consecutiveWmiFailures{ 0 };
        int m_consecutiveIoctlFailures{ 0 };
        BuiltinBrightnessBackend m_activeBackend{ BuiltinBrightnessBackend::Wmi };
    };

#ifdef _WIN32
    namespace Detail
    {
        // 内联定义 CLSID_WbemLocator 与 IID_IWbemLocator，彻底避免链接 wbemuuid.lib
        inline constexpr CLSID kClsidWbemLocator = {
            0x4590f811, 0x1d3a, 0x11d0, { 0x89, 0x1f, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24 }
        };
        inline constexpr IID kIidIWbemLocator = {
            0xdc12a687, 0x737f, 0x11cf, { 0x88, 0x4d, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24 }
        };

#ifndef IOCTL_VIDEO_QUERY_SUPPORTED_BRIGHTNESS
        inline constexpr DWORD kIoctlVideoQuerySupportedBrightness =
            CTL_CODE(FILE_DEVICE_VIDEO, 0x125, METHOD_BUFFERED, FILE_ANY_ACCESS);
#else
        inline constexpr DWORD kIoctlVideoQuerySupportedBrightness = IOCTL_VIDEO_QUERY_SUPPORTED_BRIGHTNESS;
#endif

#ifndef IOCTL_VIDEO_QUERY_DISPLAY_BRIGHTNESS
        inline constexpr DWORD kIoctlVideoQueryDisplayBrightness =
            CTL_CODE(FILE_DEVICE_VIDEO, 0x126, METHOD_BUFFERED, FILE_ANY_ACCESS);
#else
        inline constexpr DWORD kIoctlVideoQueryDisplayBrightness = IOCTL_VIDEO_QUERY_DISPLAY_BRIGHTNESS;
#endif

#ifndef IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS
        inline constexpr DWORD kIoctlVideoSetDisplayBrightness =
            CTL_CODE(FILE_DEVICE_VIDEO, 0x127, METHOD_BUFFERED, FILE_ANY_ACCESS);
#else
        inline constexpr DWORD kIoctlVideoSetDisplayBrightness = IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS;
#endif

        inline constexpr UCHAR kDisplayPolicyBoth = 0x03;

        struct DisplayBrightnessPacket
        {
            UCHAR ucDisplayPolicy{ kDisplayPolicyBoth };
            UCHAR ucACBrightness{ 0 };
            UCHAR ucDCBrightness{ 0 };
        };

        // 严格区分 S_OK/S_FALSE 与 RPC_E_CHANGED_MODE，杜绝误调 CoUninitialize
        class ScopedComInit
        {
        public:
            explicit ScopedComInit(DWORD coInit = COINIT_MULTITHREADED) noexcept
            {
                m_hr = ::CoInitializeEx(nullptr, coInit);
                if (m_hr == S_OK || m_hr == S_FALSE)
                {
                    m_shouldUninit = true;
                }
            }

            ~ScopedComInit() noexcept
            {
                if (m_shouldUninit)
                {
                    ::CoUninitialize();
                }
            }

            bool IsUsable() const noexcept
            {
                return SUCCEEDED(m_hr) || m_hr == RPC_E_CHANGED_MODE;
            }

            ScopedComInit(ScopedComInit const&) = delete;
            ScopedComInit& operator=(ScopedComInit const&) = delete;

        private:
            HRESULT m_hr{ E_FAIL };
            bool m_shouldUninit{ false };
        };

        template <typename T>
        class ScopedComPtr
        {
        public:
            ScopedComPtr() noexcept = default;
            explicit ScopedComPtr(T* ptr) noexcept : m_ptr(ptr) {}
            ~ScopedComPtr() noexcept { Reset(); }

            ScopedComPtr(ScopedComPtr const&) = delete;
            ScopedComPtr& operator=(ScopedComPtr const&) = delete;

            ScopedComPtr(ScopedComPtr&& other) noexcept : m_ptr(other.m_ptr)
            {
                other.m_ptr = nullptr;
            }

            ScopedComPtr& operator=(ScopedComPtr&& other) noexcept
            {
                if (this != &other)
                {
                    Reset();
                    m_ptr = other.m_ptr;
                    other.m_ptr = nullptr;
                }
                return *this;
            }

            T* Get() const noexcept { return m_ptr; }
            T* operator->() const noexcept { return m_ptr; }
            explicit operator bool() const noexcept { return m_ptr != nullptr; }

            T** Put() noexcept
            {
                Reset();
                return &m_ptr;
            }

            void** PutVoid() noexcept
            {
                Reset();
                return reinterpret_cast<void**>(&m_ptr);
            }

            void Reset(T* ptr = nullptr) noexcept
            {
                if (m_ptr)
                {
                    m_ptr->Release();
                }
                m_ptr = ptr;
            }

        private:
            T* m_ptr{ nullptr };
        };

        class ScopedBstr
        {
        public:
            ScopedBstr() noexcept = default;
            explicit ScopedBstr(wchar_t const* text) noexcept
                : m_bstr(text ? ::SysAllocString(text) : nullptr)
            {
            }
            ~ScopedBstr() noexcept { Reset(); }

            ScopedBstr(ScopedBstr const&) = delete;
            ScopedBstr& operator=(ScopedBstr const&) = delete;

            BSTR Get() const noexcept { return m_bstr; }
            explicit operator bool() const noexcept { return m_bstr != nullptr; }

            void Reset(BSTR next = nullptr) noexcept
            {
                if (m_bstr)
                {
                    ::SysFreeString(m_bstr);
                }
                m_bstr = next;
            }

        private:
            BSTR m_bstr{ nullptr };
        };

        class ScopedVariant
        {
        public:
            ScopedVariant() noexcept { ::VariantInit(&m_var); }
            ~ScopedVariant() noexcept { ::VariantClear(&m_var); }

            ScopedVariant(ScopedVariant const&) = delete;
            ScopedVariant& operator=(ScopedVariant const&) = delete;

            VARIANT* Ptr() noexcept { return &m_var; }
            VARIANT const& Ref() const noexcept { return m_var; }
            VARIANT& Ref() noexcept { return m_var; }

            void Clear() noexcept { ::VariantClear(&m_var); }

        private:
            VARIANT m_var{};
        };

        class ScopedHandle
        {
        public:
            explicit ScopedHandle(HANDLE h = INVALID_HANDLE_VALUE) noexcept : m_handle(h) {}
            ~ScopedHandle() noexcept { Close(); }

            ScopedHandle(ScopedHandle const&) = delete;
            ScopedHandle& operator=(ScopedHandle const&) = delete;

            HANDLE Get() const noexcept { return m_handle; }
            bool IsValid() const noexcept
            {
                return m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE;
            }

            void Reset(HANDLE h = INVALID_HANDLE_VALUE) noexcept
            {
                Close();
                m_handle = h;
            }

            void Close() noexcept
            {
                if (IsValid())
                {
                    ::CloseHandle(m_handle);
                    m_handle = INVALID_HANDLE_VALUE;
                }
            }

        private:
            HANDLE m_handle{ INVALID_HANDLE_VALUE };
        };

        inline bool ConnectRootWmi(ScopedComPtr<IWbemServices>& outServices) noexcept
        {
            ScopedComPtr<IWbemLocator> locator;
            HRESULT hr = ::CoCreateInstance(
                kClsidWbemLocator,
                nullptr,
                CLSCTX_INPROC_SERVER,
                kIidIWbemLocator,
                locator.PutVoid());
            if (FAILED(hr) || !locator) return false;

            ScopedBstr ns(L"ROOT\\WMI");
            if (!ns) return false;

            hr = locator->ConnectServer(
                ns.Get(),
                nullptr,
                nullptr,
                nullptr,
                0,
                nullptr,
                nullptr,
                outServices.Put());
            if (FAILED(hr) || !outServices) return false;

            hr = ::CoSetProxyBlanket(
                outServices.Get(),
                RPC_C_AUTHN_WINNT,
                RPC_C_AUTHZ_NONE,
                nullptr,
                RPC_C_AUTHN_LEVEL_CALL,
                RPC_C_IMP_LEVEL_IMPERSONATE,
                nullptr,
                EOAC_NONE);
            return SUCCEEDED(hr);
        }

        inline std::optional<uint8_t> ExtractVariantByte(VARIANT const& v) noexcept
        {
            switch (v.vt)
            {
            case VT_UI1: return v.bVal;
            case VT_I1: return static_cast<uint8_t>(std::clamp<int>(v.cVal, 0, 255));
            case VT_UI2: return static_cast<uint8_t>(std::min<USHORT>(v.uiVal, 255));
            case VT_I2: return static_cast<uint8_t>(std::clamp<int>(v.iVal, 0, 255));
            case VT_UI4: return static_cast<uint8_t>(std::min<ULONG>(v.ulVal, 255));
            case VT_I4: return static_cast<uint8_t>(std::clamp<long>(v.lVal, 0L, 255L));
            default: return std::nullopt;
            }
        }

        inline std::vector<uint8_t> ExtractVariantByteArray(VARIANT const& v)
        {
            std::vector<uint8_t> levels;
            if ((v.vt & VT_ARRAY) == 0 || !v.parray) return levels;

            VARTYPE const elemType = static_cast<VARTYPE>(v.vt & VT_TYPEMASK);
            if (elemType != VT_UI1) return levels;

            LONG lBound = 0;
            LONG uBound = -1;
            if (FAILED(::SafeArrayGetLBound(v.parray, 1, &lBound))
                || FAILED(::SafeArrayGetUBound(v.parray, 1, &uBound))
                || uBound < lBound)
            {
                return levels;
            }

            void* rawPtr = nullptr;
            if (FAILED(::SafeArrayAccessData(v.parray, &rawPtr)) || !rawPtr)
            {
                return levels;
            }
            BYTE const* rawData = static_cast<BYTE const*>(rawPtr);

            size_t const count = static_cast<size_t>(uBound - lBound + 1);
            levels.assign(rawData, rawData + count);
            ::SafeArrayUnaccessData(v.parray);
            return levels;
        }

        inline std::optional<BuiltinBrightnessReading> QueryBrightnessWmiOnce()
        {
            ScopedComInit com;
            if (!com.IsUsable()) return std::nullopt;

            ScopedComPtr<IWbemServices> services;
            if (!ConnectRootWmi(services)) return std::nullopt;

            ScopedBstr wql(L"WQL");
            ScopedBstr query(L"SELECT CurrentBrightness, Level FROM WmiMonitorBrightness WHERE Active = TRUE");
            if (!wql || !query) return std::nullopt;

            ScopedComPtr<IEnumWbemClassObject> enumerator;
            HRESULT hr = services->ExecQuery(
                wql.Get(),
                query.Get(),
                WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                nullptr,
                enumerator.Put());
            if (FAILED(hr) || !enumerator) return std::nullopt;

            ScopedComPtr<IWbemClassObject> obj;
            ULONG returned = 0;
            hr = enumerator->Next(WBEM_INFINITE, 1, obj.Put(), &returned);
            if (FAILED(hr) || returned == 0 || !obj) return std::nullopt;

            ScopedVariant curVar;
            if (FAILED(obj->Get(L"CurrentBrightness", 0, curVar.Ptr(), nullptr, nullptr)))
            {
                return std::nullopt;
            }
            auto rawLevel = ExtractVariantByte(curVar.Ref());
            if (!rawLevel.has_value()) return std::nullopt;

            ScopedVariant levelsVar;
            std::vector<uint8_t> levels;
            if (SUCCEEDED(obj->Get(L"Level", 0, levelsVar.Ptr(), nullptr, nullptr)))
            {
                levels = ExtractVariantByteArray(levelsVar.Ref());
            }

            BuiltinBrightnessReading reading;
            reading.rawLevel = *rawLevel;
            reading.supportedLevels = std::move(levels);
            reading.percent = NormalizeLevelToPercent(reading.rawLevel, reading.supportedLevels);
            reading.backend = BuiltinBrightnessBackend::Wmi;
            return reading;
        }

        inline bool SetBrightnessWmiOnce(uint8_t level) noexcept
        {
            try
            {
                ScopedComInit com;
                if (!com.IsUsable()) return false;

                ScopedComPtr<IWbemServices> services;
                if (!ConnectRootWmi(services)) return false;

                ScopedBstr wql(L"WQL");
                ScopedBstr query(L"SELECT InstanceName FROM WmiMonitorBrightnessMethods WHERE Active = TRUE");
                ScopedBstr className(L"WmiMonitorBrightnessMethods");
                ScopedBstr methodName(L"WmiSetBrightness");
                if (!wql || !query || !className || !methodName) return false;

                ScopedComPtr<IWbemClassObject> methodClass;
                HRESULT hr = services->GetObject(className.Get(), 0, nullptr, methodClass.Put(), nullptr);
                if (FAILED(hr) || !methodClass) return false;

                ScopedComPtr<IWbemClassObject> inParamsDef;
                hr = methodClass->GetMethod(methodName.Get(), 0, inParamsDef.Put(), nullptr);
                if (FAILED(hr) || !inParamsDef) return false;

                ScopedComPtr<IEnumWbemClassObject> enumerator;
                hr = services->ExecQuery(
                    wql.Get(),
                    query.Get(),
                    WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                    nullptr,
                    enumerator.Put());
                if (FAILED(hr) || !enumerator) return false;

                bool anySucceeded = false;
                while (true)
                {
                    ScopedComPtr<IWbemClassObject> instanceObj;
                    ULONG returned = 0;
                    hr = enumerator->Next(WBEM_INFINITE, 1, instanceObj.Put(), &returned);
                    if (FAILED(hr) || returned == 0 || !instanceObj) break;

                    ScopedVariant pathVar;
                    if (FAILED(instanceObj->Get(L"__PATH", 0, pathVar.Ptr(), nullptr, nullptr))
                        || pathVar.Ref().vt != VT_BSTR
                        || !pathVar.Ref().bstrVal)
                    {
                        continue;
                    }

                    ScopedComPtr<IWbemClassObject> inParams;
                    hr = inParamsDef->SpawnInstance(0, inParams.Put());
                    if (FAILED(hr) || !inParams) continue;

                    ScopedVariant timeoutVar;
                    timeoutVar.Ref().vt = VT_I4;
                    timeoutVar.Ref().lVal = 0;
                    if (FAILED(inParams->Put(L"Timeout", 0, timeoutVar.Ptr(), 0))) continue;

                    ScopedVariant brightnessVar;
                    brightnessVar.Ref().vt = VT_UI1;
                    brightnessVar.Ref().bVal = static_cast<BYTE>(level);
                    if (FAILED(inParams->Put(L"Brightness", 0, brightnessVar.Ptr(), 0))) continue;

                    ScopedComPtr<IWbemClassObject> outParams;
                    hr = services->ExecMethod(
                        pathVar.Ref().bstrVal,
                        methodName.Get(),
                        0,
                        nullptr,
                        inParams.Get(),
                        outParams.Put(),
                        nullptr);
                    if (SUCCEEDED(hr))
                    {
                        anySucceeded = true;
                    }
                }
                return anySucceeded;
            }
            catch (...)
            {
                return false;
            }
        }

        inline std::optional<BuiltinBrightnessReading> QueryBrightnessLcdIoctlOnce()
        {
            ScopedHandle lcd(::CreateFileW(
                L"\\\\.\\LCD",
                GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr,
                OPEN_EXISTING,
                0,
                nullptr));
            if (!lcd.IsValid())
            {
                lcd.Reset(::CreateFileW(
                    L"\\\\.\\LCD",
                    GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr,
                    OPEN_EXISTING,
                    0,
                    nullptr));
            }
            if (!lcd.IsValid()) return std::nullopt;

            DisplayBrightnessPacket cur{};
            DWORD bytesReturned = 0;
            if (!::DeviceIoControl(
                lcd.Get(),
                kIoctlVideoQueryDisplayBrightness,
                nullptr,
                0,
                &cur,
                sizeof(cur),
                &bytesReturned,
                nullptr))
            {
                return std::nullopt;
            }

            std::array<UCHAR, 256> rawLevels{};
            DWORD levelsBytes = 0;
            std::vector<uint8_t> supported;
            if (::DeviceIoControl(
                lcd.Get(),
                kIoctlVideoQuerySupportedBrightness,
                nullptr,
                0,
                rawLevels.data(),
                static_cast<DWORD>(rawLevels.size()),
                &levelsBytes,
                nullptr) && levelsBytes > 0)
            {
                size_t const count = std::min<size_t>(levelsBytes, rawLevels.size());
                supported.assign(rawLevels.begin(), rawLevels.begin() + count);
            }

            uint8_t const currentRaw =
                (cur.ucDisplayPolicy == 0x02u) ? cur.ucDCBrightness : cur.ucACBrightness;
            BuiltinBrightnessReading reading;
            reading.rawLevel = currentRaw;
            reading.supportedLevels = std::move(supported);
            reading.percent = NormalizeLevelToPercent(currentRaw, reading.supportedLevels);
            reading.backend = BuiltinBrightnessBackend::LcdIoctl;
            return reading;
        }

        inline bool SetBrightnessLcdIoctlOnce(uint8_t level) noexcept
        {
            ScopedHandle lcd(::CreateFileW(
                L"\\\\.\\LCD",
                GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr,
                OPEN_EXISTING,
                0,
                nullptr));
            if (!lcd.IsValid()) return false;

            DisplayBrightnessPacket packet{};
            packet.ucDisplayPolicy = kDisplayPolicyBoth;
            packet.ucACBrightness = level;
            packet.ucDCBrightness = level;

            DWORD bytesReturned = 0;
            return ::DeviceIoControl(
                lcd.Get(),
                kIoctlVideoSetDisplayBrightness,
                &packet,
                sizeof(packet),
                nullptr,
                0,
                &bytesReturned,
                nullptr) != FALSE;
        }
    } // namespace Detail
#endif

    // Tier 0 笔记本内屏亮度控制器（自动协调 WMI 与 \\.\LCD IOCTL 回退并缓存离散支持档位）
    class Controller
    {
    public:
        static Controller& Instance() noexcept
        {
            static Controller instance;
            return instance;
        }

        std::optional<BuiltinBrightnessReading> QueryBrightness()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
#ifdef _WIN32
            auto reading = m_policy.ExecuteRead(
                [] { return Detail::QueryBrightnessWmiOnce(); },
                [] { return Detail::QueryBrightnessLcdIoctlOnce(); });
            if (reading.has_value())
            {
                m_cachedSupportedLevels = reading->supportedLevels;
            }
            return reading;
#else
            return std::nullopt;
#endif
        }

        bool SetBrightnessPercent(int percent, BuiltinBrightnessBackend* outUsed = nullptr)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            uint8_t const level = DenormalizePercentToLevel(percent, m_cachedSupportedLevels);
#ifdef _WIN32
            return m_policy.ExecuteWrite(
                [level] { return Detail::SetBrightnessWmiOnce(level); },
                [level] { return Detail::SetBrightnessLcdIoctlOnce(level); },
                outUsed);
#else
            (void)level;
            if (outUsed) *outUsed = BuiltinBrightnessBackend::Unavailable;
            return false;
#endif
        }

        BuiltinBrightnessBackend ActiveBackend() const noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_policy.ActiveBackend();
        }

        void ResetFallbackPolicy() noexcept
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_policy.Reset();
            m_cachedSupportedLevels.clear();
        }

    private:
        Controller() = default;
        ~Controller() = default;
        Controller(Controller const&) = delete;
        Controller& operator=(Controller const&) = delete;

        mutable std::mutex m_mutex;
        WmiBrightnessFallbackPolicy m_policy;
        std::vector<uint8_t> m_cachedSupportedLevels;
    };
} // namespace WmiBuiltinBrightness
