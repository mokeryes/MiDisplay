#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <combaseapi.h>
#include <mmdeviceapi.h>
#include <propidl.h>
#ifdef _MSC_VER
#pragma comment(lib, "ole32.lib")
#endif
#endif

// Windows EndpointFormFactor 数值常量（与 <mmdeviceapi.h> 保持一致，供跨平台纯逻辑与单测复用）
inline constexpr uint32_t kAudioFormFactorRemoteNetworkDevice = 0;
inline constexpr uint32_t kAudioFormFactorSpeakers = 1;
inline constexpr uint32_t kAudioFormFactorLineLevel = 2;
inline constexpr uint32_t kAudioFormFactorHeadphones = 3;
inline constexpr uint32_t kAudioFormFactorMicrophone = 4;
inline constexpr uint32_t kAudioFormFactorHeadset = 5;
inline constexpr uint32_t kAudioFormFactorHandset = 6;
inline constexpr uint32_t kAudioFormFactorUnknownDigitalPassthrough = 7;
inline constexpr uint32_t kAudioFormFactorSpdif = 8;
inline constexpr uint32_t kAudioFormFactorDigitalAudioDisplayDevice = 9;
inline constexpr uint32_t kAudioFormFactorUnknown = 10;

enum class AudioOutputCategory
{
    Unknown,
    Hdmi,
    DisplayPort,
    Thunderbolt,
    Bluetooth,
    Usb,
    BuiltIn,
    Headphones,
    Virtual
};

enum class AudioVolumeRoutingMode
{
    FollowActiveOutputDevice = 0,
    AlwaysControlCursorMonitor = 1
};

struct AudioOutputEndpointInfo
{
    AudioOutputCategory category = AudioOutputCategory::Unknown;
    std::string friendlyName;

    [[nodiscard]] bool isExternalDisplayAudio() const noexcept
    {
        return category == AudioOutputCategory::Hdmi
            || category == AudioOutputCategory::DisplayPort
            || category == AudioOutputCategory::Thunderbolt;
    }
};

namespace AudioOutputDetail
{
    [[nodiscard]] inline std::string ToAsciiLower(std::string_view input)
    {
        std::string out;
        out.reserve(input.size());
        for (unsigned char ch : input)
        {
            out.push_back(static_cast<char>(std::tolower(ch)));
        }
        return out;
    }

    [[nodiscard]] inline bool ContainsAny(std::string_view haystack, std::initializer_list<std::string_view> needles)
    {
        for (std::string_view needle : needles)
        {
            if (!needle.empty() && haystack.find(needle) != std::string_view::npos)
            {
                return true;
            }
        }
        return false;
    }
} // namespace AudioOutputDetail

[[nodiscard]] inline AudioOutputCategory ClassifyWindowsEndpoint(
    uint32_t formFactor,
    std::string_view friendlyNameLower)
{
    const std::string lower = AudioOutputDetail::ToAsciiLower(friendlyNameLower);

    // 1. Windows 明确标记为外接数字显示音频设备（HDMI / DisplayPort / Thunderbolt）
    if (formFactor == kAudioFormFactorDigitalAudioDisplayDevice)
    {
        if (AudioOutputDetail::ContainsAny(lower, { "thunderbolt", "tb3", "tb4" }))
        {
            return AudioOutputCategory::Thunderbolt;
        }
        if (AudioOutputDetail::ContainsAny(lower, { "displayport", "dp audio", "(dp", " dp" }))
        {
            return AudioOutputCategory::DisplayPort;
        }
        return AudioOutputCategory::Hdmi;
    }

    // 2. 虚拟音频与网络音频设备
    if (formFactor == kAudioFormFactorRemoteNetworkDevice ||
        AudioOutputDetail::ContainsAny(lower, {
            "virtual", "vb-audio", "voicemeeter", "cable input",
            "steam streaming", "blackhole", "sonar", "obs audio"
        }))
    {
        return AudioOutputCategory::Virtual;
    }

    // 3. 蓝牙音频（优先于通用 Headphones/Headset 识别 AirPods / 蓝牙耳机）
    if (AudioOutputDetail::ContainsAny(lower, {
            "bluetooth", "airpods", "hands-free", "bthhfenum", "bth ", "le audio"
        }))
    {
        return AudioOutputCategory::Bluetooth;
    }

    // 4. 耳机 / 耳麦 / 听筒
    if (formFactor == kAudioFormFactorHeadphones ||
        formFactor == kAudioFormFactorHeadset ||
        formFactor == kAudioFormFactorHandset ||
        AudioOutputDetail::ContainsAny(lower, { "headphone", "headset", "earphone", "earbud" }))
    {
        return AudioOutputCategory::Headphones;
    }

    // 5. USB 声卡 / DAC / 外置音频接口
    if (AudioOutputDetail::ContainsAny(lower, { "usb", "dac" }))
    {
        return AudioOutputCategory::Usb;
    }

    // 6. 本机内置扬声器 / 3.5mm 模拟线路输出（非外接显示音频）
    if (formFactor == kAudioFormFactorSpeakers || formFactor == kAudioFormFactorLineLevel)
    {
        return AudioOutputCategory::BuiltIn;
    }

    // 7. 未知形态因子兜底：仅当名称显式包含显示音频通道关键字时归为显示音频
    if (formFactor == kAudioFormFactorUnknown || formFactor == kAudioFormFactorUnknownDigitalPassthrough)
    {
        if (AudioOutputDetail::ContainsAny(lower, { "thunderbolt" }))
        {
            return AudioOutputCategory::Thunderbolt;
        }
        if (AudioOutputDetail::ContainsAny(lower, { "displayport" }))
        {
            return AudioOutputCategory::DisplayPort;
        }
        if (AudioOutputDetail::ContainsAny(lower, { "hdmi" }))
        {
            return AudioOutputCategory::Hdmi;
        }
    }

    return AudioOutputCategory::Unknown;
}

[[nodiscard]] inline bool ShouldCaptureMonitorVolume(
    AudioVolumeRoutingMode mode,
    const AudioOutputEndpointInfo& activeOutput,
    bool cursorOnExternalMonitor,
    bool monitorSupportsVolume) noexcept
{
    if (!cursorOnExternalMonitor || !monitorSupportsVolume)
    {
        return false;
    }
    if (mode == AudioVolumeRoutingMode::AlwaysControlCursorMonitor)
    {
        return true;
    }
    return activeOutput.isExternalDisplayAudio();
}

#ifdef _WIN32
namespace AudioOutputWin32
{
    // 内联 PROPERTYKEY 常量，避免依赖 INITGUID 引发多翻译单元重复定义或链接符号缺失
    inline constexpr PROPERTYKEY kPkeyAudioEndpointFormFactor = {
        { 0x1da5d803, 0xd492, 0x4edd, { 0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e } },
        0
    };

    inline constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
        { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } },
        14
    };

    template <typename T>
    class ComPtr
    {
    public:
        ComPtr() = default;
        ~ComPtr() { Reset(); }

        ComPtr(const ComPtr&) = delete;
        ComPtr& operator=(const ComPtr&) = delete;

        T* Get() const noexcept { return m_ptr; }
        T* operator->() const noexcept { return m_ptr; }
        T** Put() noexcept
        {
            Reset();
            return &m_ptr;
        }
        explicit operator bool() const noexcept { return m_ptr != nullptr; }

        void Reset() noexcept
        {
            if (m_ptr)
            {
                m_ptr->Release();
                m_ptr = nullptr;
            }
        }

    private:
        T* m_ptr{ nullptr };
    };

    class PropVariantGuard
    {
    public:
        PropVariantGuard() noexcept { PropVariantInit(&m_var); }
        ~PropVariantGuard() noexcept { PropVariantClear(&m_var); }

        PropVariantGuard(const PropVariantGuard&) = delete;
        PropVariantGuard& operator=(const PropVariantGuard&) = delete;

        PROPVARIANT* Get() noexcept { return &m_var; }
        const PROPVARIANT& Value() const noexcept { return m_var; }

    private:
        PROPVARIANT m_var{};
    };

    class CoInitGuard
    {
    public:
        CoInitGuard() noexcept
        {
            const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (hr == S_OK || hr == S_FALSE)
            {
                m_shouldUninit = true;
                m_ready = true;
            }
            else if (hr == RPC_E_CHANGED_MODE)
            {
                // 线程已以 STA 初始化 COM：可安全调用 COM，但不可配对 CoUninitialize
                m_shouldUninit = false;
                m_ready = true;
            }
        }

        ~CoInitGuard() noexcept
        {
            if (m_shouldUninit)
            {
                CoUninitialize();
            }
        }

        CoInitGuard(const CoInitGuard&) = delete;
        CoInitGuard& operator=(const CoInitGuard&) = delete;

        [[nodiscard]] bool Ready() const noexcept { return m_ready; }

    private:
        bool m_shouldUninit{ false };
        bool m_ready{ false };
    };

    [[nodiscard]] inline std::string WideToUtf8(std::wstring_view wide)
    {
        if (wide.empty()) return {};
        const int needed = WideCharToMultiByte(
            CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
        if (needed <= 0) return {};
        std::string utf8(static_cast<std::size_t>(needed), '\0');
        WideCharToMultiByte(
            CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), needed, nullptr, nullptr);
        return utf8;
    }
} // namespace AudioOutputWin32

class AudioOutputMonitor
{
public:
    [[nodiscard]] static AudioOutputEndpointInfo QueryDefaultOutput()
    {
        AudioOutputEndpointInfo info;
        AudioOutputWin32::CoInitGuard comInit;
        if (!comInit.Ready())
        {
            return info;
        }

        AudioOutputWin32::ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(enumerator.Put()));
        if (FAILED(hr) || !enumerator)
        {
            return info;
        }

        AudioOutputWin32::ComPtr<IMMDevice> device;
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.Put());
        if (FAILED(hr) || !device)
        {
            return info;
        }

        AudioOutputWin32::ComPtr<IPropertyStore> store;
        hr = device->OpenPropertyStore(STGM_READ, store.Put());
        if (FAILED(hr) || !store)
        {
            return info;
        }

        uint32_t formFactor = kAudioFormFactorUnknown;
        {
            AudioOutputWin32::PropVariantGuard propFormFactor;
            if (SUCCEEDED(store->GetValue(AudioOutputWin32::kPkeyAudioEndpointFormFactor, propFormFactor.Get())) &&
                propFormFactor.Value().vt == VT_UI4)
            {
                formFactor = propFormFactor.Value().ulVal;
            }
        }

        {
            AudioOutputWin32::PropVariantGuard propName;
            if (SUCCEEDED(store->GetValue(AudioOutputWin32::kPkeyDeviceFriendlyName, propName.Get())) &&
                propName.Value().vt == VT_LPWSTR &&
                propName.Value().pwszVal != nullptr)
            {
                info.friendlyName = AudioOutputWin32::WideToUtf8(propName.Value().pwszVal);
            }
        }

        info.category = ClassifyWindowsEndpoint(formFactor, AudioOutputDetail::ToAsciiLower(info.friendlyName));
        return info;
    }
};
#endif
