#include "DdcMonitor.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <physicalmonitorenumerationapi.h>
#include <lowlevelmonitorconfigurationapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace DdcMonitor
{
    namespace
    {
        using FnGetNumberOfPhysicalMonitorsFromHMONITOR = BOOL(WINAPI*)(HMONITOR, LPDWORD);
        using FnGetPhysicalMonitorsFromHMONITOR = BOOL(WINAPI*)(HMONITOR, DWORD, LPPHYSICAL_MONITOR);
        using FnDestroyPhysicalMonitors = BOOL(WINAPI*)(DWORD, LPPHYSICAL_MONITOR);
        using FnGetVCPFeatureAndVCPFeatureReply = BOOL(WINAPI*)(HANDLE, BYTE, LPMC_VCP_CODE_TYPE, LPDWORD, LPDWORD);
        using FnSetVCPFeature = BOOL(WINAPI*)(HANDLE, BYTE, DWORD);
        using FnGetCapabilitiesStringLength = BOOL(WINAPI*)(HANDLE, LPDWORD);
        using FnCapabilitiesRequestAndCapabilitiesReply = BOOL(WINAPI*)(HANDLE, LPSTR, DWORD);

        struct Dxva2Api
        {
            HMODULE module{ nullptr };
            FnGetNumberOfPhysicalMonitorsFromHMONITOR getNumberOfPhysicalMonitors{ nullptr };
            FnGetPhysicalMonitorsFromHMONITOR getPhysicalMonitors{ nullptr };
            FnDestroyPhysicalMonitors destroyPhysicalMonitors{ nullptr };
            FnGetVCPFeatureAndVCPFeatureReply getVcpFeature{ nullptr };
            FnSetVCPFeature setVcpFeature{ nullptr };
            FnGetCapabilitiesStringLength getCapabilitiesLength{ nullptr };
            FnCapabilitiesRequestAndCapabilitiesReply getCapabilities{ nullptr };
            bool loaded{ false };

            Dxva2Api() noexcept
            {
                module = ::LoadLibraryExW(L"dxva2.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                if (!module)
                {
                    module = ::LoadLibraryW(L"dxva2.dll");
                }
                if (!module) return;

                getNumberOfPhysicalMonitors = reinterpret_cast<FnGetNumberOfPhysicalMonitorsFromHMONITOR>(
                    ::GetProcAddress(module, "GetNumberOfPhysicalMonitorsFromHMONITOR"));
                getPhysicalMonitors = reinterpret_cast<FnGetPhysicalMonitorsFromHMONITOR>(
                    ::GetProcAddress(module, "GetPhysicalMonitorsFromHMONITOR"));
                destroyPhysicalMonitors = reinterpret_cast<FnDestroyPhysicalMonitors>(
                    ::GetProcAddress(module, "DestroyPhysicalMonitors"));
                getVcpFeature = reinterpret_cast<FnGetVCPFeatureAndVCPFeatureReply>(
                    ::GetProcAddress(module, "GetVCPFeatureAndVCPFeatureReply"));
                setVcpFeature = reinterpret_cast<FnSetVCPFeature>(
                    ::GetProcAddress(module, "SetVCPFeature"));
                getCapabilitiesLength = reinterpret_cast<FnGetCapabilitiesStringLength>(
                    ::GetProcAddress(module, "GetCapabilitiesStringLength"));
                getCapabilities = reinterpret_cast<FnCapabilitiesRequestAndCapabilitiesReply>(
                    ::GetProcAddress(module, "CapabilitiesRequestAndCapabilitiesReply"));

                loaded = (getNumberOfPhysicalMonitors != nullptr
                    && getPhysicalMonitors != nullptr
                    && destroyPhysicalMonitors != nullptr
                    && getVcpFeature != nullptr
                    && setVcpFeature != nullptr);
            }

            ~Dxva2Api() noexcept
            {
                if (module)
                {
                    ::FreeLibrary(module);
                    module = nullptr;
                }
            }
        };

        Dxva2Api const& GetDxva2() noexcept
        {
            static Dxva2Api api;
            return api;
        }

        struct FindMonitorCtx
        {
            std::wstring targetGdiName;
            HMONITOR found{ nullptr };
        };

        BOOL CALLBACK FindHMonitorProc(HMONITOR hMon, HDC, LPRECT, LPARAM lParam)
        {
            auto* ctx = reinterpret_cast<FindMonitorCtx*>(lParam);
            if (!ctx) return FALSE;
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(hMon, &mi) && ctx->targetGdiName == mi.szDevice)
            {
                ctx->found = hMon;
                return FALSE;
            }
            return TRUE;
        }

        HMONITOR FindHMonitorByGdiName(std::wstring const& gdiDeviceName) noexcept
        {
            if (gdiDeviceName.empty()) return nullptr;
            FindMonitorCtx ctx{ gdiDeviceName, nullptr };
            ::EnumDisplayMonitors(nullptr, nullptr, &FindHMonitorProc, reinterpret_cast<LPARAM>(&ctx));
            return ctx.found;
        }

        uint64_t NowMonotonicMs() noexcept
        {
            using namespace std::chrono;
            return static_cast<uint64_t>(
                duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
        }

        struct PhysicalMonitorHandles
        {
            std::wstring gdiDeviceName;
            std::vector<PHYSICAL_MONITOR> handles;

            ~PhysicalMonitorHandles() noexcept
            {
                Release();
            }

            void Release() noexcept
            {
                if (!handles.empty())
                {
                    auto const& api = GetDxva2();
                    if (api.loaded && api.destroyPhysicalMonitors)
                    {
                        api.destroyPhysicalMonitors(
                            static_cast<DWORD>(handles.size()),
                            handles.data());
                    }
                    handles.clear();
                }
                gdiDeviceName.clear();
            }

            HANDLE PrimaryHandle() const noexcept
            {
                return handles.empty() ? nullptr : handles.front().hPhysicalMonitor;
            }
        };

        // 克隆/复制模式下 HMONITOR 可能关联多个 PHYSICAL_MONITOR：
        // 亮度(0x10)/对比度(0x12)/音量(0x62)/静音(0x8D) 向全部有效句柄广播写入（任一成功即成功），
        // 切源(0x60/0xF4) 仅写入主句柄，避免复制模式下两台物理屏被同时误切源。
        bool BroadcastSetVcp(
            Dxva2Api const& api,
            PhysicalMonitorHandles const& handles,
            uint8_t vcpCode,
            uint32_t rawValue) noexcept
        {
            if (!api.loaded || !api.setVcpFeature || handles.handles.empty())
            {
                return false;
            }
            bool const shouldBroadcast =
                (vcpCode == DdcProtocol::kVcpBrightness)
                || (vcpCode == DdcProtocol::kVcpContrast)
                || (vcpCode == DdcProtocol::kVcpSpeakerVolume)
                || (vcpCode == DdcProtocol::kVcpAudioMute);
            if (!shouldBroadcast)
            {
                HANDLE primary = handles.PrimaryHandle();
                if (!primary) return false;
                return api.setVcpFeature(primary, vcpCode, rawValue) != FALSE;
            }
            auto summary = DdcProtocol::BroadcastVcpWrite(
                handles.handles,
                [&](PHYSICAL_MONITOR const& pm) noexcept -> bool {
                    if (!pm.hPhysicalMonitor) return false;
                    return api.setVcpFeature(pm.hPhysicalMonitor, vcpCode, rawValue) != FALSE;
                });
            return summary.AnySucceeded();
        }

        bool ResolveHandlesForGdi(std::wstring const& gdiDeviceName, PhysicalMonitorHandles& out)
        {
            auto const& api = GetDxva2();
            if (!api.loaded || gdiDeviceName.empty()) return false;

            if (!out.handles.empty() && out.gdiDeviceName == gdiDeviceName)
            {
                return true;
            }
            out.Release();

            HMONITOR hMon = FindHMonitorByGdiName(gdiDeviceName);
            if (!hMon) return false;

            DWORD count = 0;
            if (!api.getNumberOfPhysicalMonitors(hMon, &count) || count == 0)
            {
                return false;
            }

            std::vector<PHYSICAL_MONITOR> raw(count);
            if (!api.getPhysicalMonitors(hMon, count, raw.data()))
            {
                return false;
            }

            out.gdiDeviceName = gdiDeviceName;
            out.handles = std::move(raw);
            return !out.handles.empty();
        }

        struct ProbeTask
        {
            std::wstring gdiDeviceName;
            std::optional<int> cachedBrightness;
            std::optional<int> cachedVolume;
            ProbeCallback callback;
        };

        struct DisplayWorker
        {
            std::wstring displayKey;
            std::mutex mutex;
            std::condition_variable cv;
            bool stopping{ false };
            uint64_t topologyEpoch{ 0 };
            std::wstring latestGdiName;
            std::deque<ProbeTask> pendingProbes;
            DdcProtocol::VcpWriteCoalescer coalescer{ DdcProtocol::kDefaultMinWriteSpacingMs };
            std::unordered_map<uint8_t, WriteCallback> writeCallbacks;
            std::thread workerThread;

            explicit DisplayWorker(std::wstring key)
                : displayKey(std::move(key))
            {
                workerThread = std::thread([this] { RunLoop(); });
            }

            ~DisplayWorker()
            {
                Stop();
            }

            void Stop()
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    stopping = true;
                    pendingProbes.clear();
                    coalescer.ClearAll();
                    writeCallbacks.clear();
                }
                cv.notify_all();
                if (workerThread.joinable())
                {
                    workerThread.join();
                }
            }

            void InvalidateHandles()
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    ++topologyEpoch;
                }
                cv.notify_all();
            }

            void EnqueueProbe(ProbeTask task)
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (stopping) return;
                    latestGdiName = task.gdiDeviceName;
                    // 仅保留最新一次探测任务，避免拓扑震荡时堆积慢速 I2C 探测
                    pendingProbes.clear();
                    pendingProbes.push_back(std::move(task));
                }
                cv.notify_one();
            }

            void EnqueueWrite(
                std::wstring const& gdiDeviceName,
                uint8_t vcpCode,
                uint32_t rawValue,
                WriteCallback callback)
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (stopping) return;
                    latestGdiName = gdiDeviceName;
                    coalescer.Enqueue(displayKey, vcpCode, rawValue, NowMonotonicMs());
                    if (callback)
                    {
                        writeCallbacks[vcpCode] = std::move(callback);
                    }
                }
                cv.notify_one();
            }

        private:
            static DdcProtocol::DdcProbeResult ExecuteProbe(
                PhysicalMonitorHandles& handles,
                ProbeTask const& task)
            {
                DdcProtocol::DdcProbeResult result;
                auto const& api = GetDxva2();
                result.dxva2Available = api.loaded;
                if (!api.loaded) return result;

                if (!ResolveHandlesForGdi(task.gdiDeviceName, handles))
                {
                    return result;
                }
                HANDLE hPhys = handles.PrimaryHandle();
                if (!hPhys) return result;
                result.handleResolved = true;

                // 1. 尝试读取 Capabilities 字符串（可选，部分显示器/转接器不支持或超时）
                DdcProtocol::ParsedCapabilities parsedCaps;
                if (api.getCapabilitiesLength && api.getCapabilities)
                {
                    DWORD capLen = 0;
                    if (api.getCapabilitiesLength(hPhys, &capLen) && capLen > 1 && capLen <= 16384)
                    {
                        std::string capBuf(capLen, '\0');
                        if (api.getCapabilities(hPhys, capBuf.data(), capLen))
                        {
                            while (!capBuf.empty() && capBuf.back() == '\0') capBuf.pop_back();
                            result.rawCapabilities = capBuf;
                            parsedCaps = DdcProtocol::ParseCapabilities(capBuf);
                            result.capabilitiesInputCodes = parsedCaps.inputSourceCodes;
                            result.capabilitiesInputCodes16 = parsedCaps.inputSourceCodes16;
                        }
                    }
                }

                // 2. 探测 VCP 0x10 亮度
                {
                    DWORD curVal = 0;
                    DWORD maxVal = 0;
                    MC_VCP_CODE_TYPE codeType{};
                    if (api.getVcpFeature(hPhys, DdcProtocol::kVcpBrightness, &codeType, &curVal, &maxVal)
                        && maxVal > 0)
                    {
                        result.brightness.RecordReadSuccess(curVal, maxVal);
                        result.ddcSupported = true;
                    }
                    else
                    {
                        bool declared = parsedCaps.SupportsVcp(DdcProtocol::kVcpBrightness);
                        result.brightness.RecordReadFailure(declared, task.cachedBrightness);
                        if (declared)
                        {
                            result.ddcSupported = true;
                        }
                    }
                }

                // 2b. 探测 VCP 0x12 硬件对比度
                {
                    DWORD curVal = 0;
                    DWORD maxVal = 0;
                    MC_VCP_CODE_TYPE codeType{};
                    if (api.getVcpFeature(hPhys, DdcProtocol::kVcpContrast, &codeType, &curVal, &maxVal)
                        && maxVal > 0)
                    {
                        result.contrast.RecordReadSuccess(curVal, maxVal);
                    }
                    else
                    {
                        bool declared = parsedCaps.SupportsVcp(DdcProtocol::kVcpContrast);
                        result.contrast.RecordReadFailure(declared);
                    }
                }

                // 3. 探测 VCP 0x62 扬声器音量
                {
                    DWORD curVal = 0;
                    DWORD maxVal = 0;
                    MC_VCP_CODE_TYPE codeType{};
                    if (api.getVcpFeature(hPhys, DdcProtocol::kVcpSpeakerVolume, &codeType, &curVal, &maxVal)
                        && maxVal > 0)
                    {
                        result.volume.RecordReadSuccess(curVal, maxVal);
                    }
                    else
                    {
                        bool declared = parsedCaps.SupportsVcp(DdcProtocol::kVcpSpeakerVolume);
                        result.volume.RecordReadFailure(declared, task.cachedVolume);
                    }
                }

                // 4. 探测 VCP 0x8D 音频静音
                {
                    DWORD curVal = 0;
                    DWORD maxVal = 0;
                    MC_VCP_CODE_TYPE codeType{};
                    if (api.getVcpFeature(hPhys, DdcProtocol::kVcpAudioMute, &codeType, &curVal, &maxVal)
                        && (curVal == DdcProtocol::kVcpMuteOn || curVal == DdcProtocol::kVcpMuteOff))
                    {
                        result.supportsVcpMute = true;
                        result.muted = (curVal == DdcProtocol::kVcpMuteOn);
                    }
                    else if (parsedCaps.SupportsVcp(DdcProtocol::kVcpAudioMute))
                    {
                        result.supportsVcpMute = true;
                    }
                }

                // 5. 探测 VCP 0x60 当前输入源并锚定本机端口
                {
                    DWORD curVal = 0;
                    DWORD maxVal = 0;
                    MC_VCP_CODE_TYPE codeType{};
                    if (api.getVcpFeature(hPhys, DdcProtocol::kVcpInputSource, &codeType, &curVal, &maxVal))
                    {
                        if (DdcProtocol::AnchorLocalInputCode(
                                result.anchoredLocalInputCode,
                                curVal,
                                result.capabilitiesInputCodes16)
                            && result.anchoredLocalInputCode.has_value())
                        {
                            result.anchoredLocalInputSpec =
                                DdcProtocol::DdcInputPortSpec::Standard(*result.anchoredLocalInputCode);
                        }
                        result.supportsInputSwitch = true;
                    }
                    else if (parsedCaps.SupportsVcp(DdcProtocol::kVcpInputSource)
                        || !result.capabilitiesInputCodes.empty()
                        || !result.capabilitiesInputCodes16.empty()
                        || result.ddcSupported)
                    {
                        // DDC 可用但 0x60 不可读（写专属固件）：仍允许单向切源
                        result.supportsInputSwitch = true;
                    }
                }

                return result;
            }

            void RunLoop()
            {
                PhysicalMonitorHandles handles;
                uint64_t localTopologyEpoch = 0;

                while (true)
                {
                    std::optional<ProbeTask> probeToRun;
                    std::optional<DdcProtocol::VcpWriteJob> writeToRun;
                    WriteCallback writeCb;
                    std::wstring gdiNameForWrite;
                    bool needInvalidate = false;

                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        while (true)
                        {
                            if (stopping)
                            {
                                break;
                            }
                            if (topologyEpoch != localTopologyEpoch)
                            {
                                localTopologyEpoch = topologyEpoch;
                                needInvalidate = true;
                                break;
                            }
                            if (!pendingProbes.empty())
                            {
                                probeToRun = std::move(pendingProbes.front());
                                pendingProbes.pop_front();
                                break;
                            }
                            uint64_t nowMs = NowMonotonicMs();
                            auto delayMs = coalescer.NextDelayMs(displayKey, nowMs);
                            if (delayMs.has_value())
                            {
                                if (*delayMs == 0)
                                {
                                    writeToRun = coalescer.TryPopReady(displayKey, nowMs);
                                    if (writeToRun)
                                    {
                                        gdiNameForWrite = latestGdiName;
                                        auto cbIt = writeCallbacks.find(writeToRun->vcpCode);
                                        if (cbIt != writeCallbacks.end())
                                        {
                                            writeCb = std::move(cbIt->second);
                                            writeCallbacks.erase(cbIt);
                                        }
                                        break;
                                    }
                                }
                                else
                                {
                                    cv.wait_for(lock, std::chrono::milliseconds(*delayMs));
                                    continue;
                                }
                            }
                            cv.wait(lock);
                        }
                        if (stopping) break;
                    }

                    if (needInvalidate)
                    {
                        handles.Release();
                        continue;
                    }

                    if (probeToRun)
                    {
                        auto res = ExecuteProbe(handles, *probeToRun);
                        if (probeToRun->callback)
                        {
                            try
                            {
                                probeToRun->callback(std::move(res));
                            }
                            catch (...)
                            {
                            }
                        }
                        continue;
                    }

                    if (writeToRun)
                    {
                        bool ok = false;
                        auto const& api = GetDxva2();
                        if (api.loaded && ResolveHandlesForGdi(gdiNameForWrite, handles))
                        {
                            ok = BroadcastSetVcp(api, handles, writeToRun->vcpCode, writeToRun->rawValue);
                            if (!ok)
                            {
                                // 全部句柄均写入失败（可能因热插拔/驱动重置失效）：销毁后重解析一次再广播
                                handles.Release();
                                if (ResolveHandlesForGdi(gdiNameForWrite, handles))
                                {
                                    ok = BroadcastSetVcp(api, handles, writeToRun->vcpCode, writeToRun->rawValue);
                                }
                            }
                        }

                        if (writeCb)
                        {
                            try
                            {
                                writeCb(ok, writeToRun->vcpCode, writeToRun->rawValue);
                            }
                            catch (...)
                            {
                            }
                        }
                    }
                }

                handles.Release();
            }
        };
    } // namespace

    struct Manager::Impl
    {
        std::mutex mutex;
        bool shutdown{ false };
        std::unordered_map<std::wstring, std::shared_ptr<DisplayWorker>> workers;

        std::shared_ptr<DisplayWorker> GetOrCreateWorker(std::wstring const& displayKey)
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (shutdown || displayKey.empty()) return nullptr;
            auto it = workers.find(displayKey);
            if (it != workers.end()) return it->second;
            auto worker = std::make_shared<DisplayWorker>(displayKey);
            workers.emplace(displayKey, worker);
            return worker;
        }
    };

    Manager::Manager()
        : m_impl(std::make_unique<Impl>())
    {
    }

    Manager::~Manager()
    {
        Shutdown();
    }

    bool Manager::IsDxva2Available() const noexcept
    {
        return GetDxva2().loaded;
    }

    void Manager::ProbeDisplayAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        std::optional<int> cachedBrightness,
        std::optional<int> cachedVolume,
        ProbeCallback onComplete)
    {
        if (auto worker = m_impl->GetOrCreateWorker(displayKey))
        {
            worker->EnqueueProbe(ProbeTask{
                gdiDeviceName,
                cachedBrightness,
                cachedVolume,
                std::move(onComplete),
            });
        }
        else if (onComplete)
        {
            onComplete(DdcProtocol::DdcProbeResult{});
        }
    }

    void Manager::WriteVcpAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        uint8_t vcpCode,
        uint32_t rawValue,
        WriteCallback onComplete)
    {
        if (auto worker = m_impl->GetOrCreateWorker(displayKey))
        {
            worker->EnqueueWrite(gdiDeviceName, vcpCode, rawValue, std::move(onComplete));
        }
        else if (onComplete)
        {
            onComplete(false, vcpCode, rawValue);
        }
    }

    void Manager::SetBrightnessAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        int percent,
        uint32_t maxValue,
        WriteCallback onComplete)
    {
        uint32_t raw = DdcProtocol::DenormalizePercentToVcp(percent, maxValue > 0 ? maxValue : 100u);
        WriteVcpAsync(displayKey, gdiDeviceName, DdcProtocol::kVcpBrightness, raw, std::move(onComplete));
    }

    void Manager::SetContrastAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        int percent,
        uint32_t maxValue,
        WriteCallback onComplete)
    {
        uint32_t raw = DdcProtocol::DenormalizePercentToVcp(percent, maxValue > 0 ? maxValue : 100u);
        WriteVcpAsync(displayKey, gdiDeviceName, DdcProtocol::kVcpContrast, raw, std::move(onComplete));
    }

    void Manager::SetVolumeAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        int percent,
        uint32_t maxValue,
        WriteCallback onComplete)
    {
        uint32_t raw = DdcProtocol::DenormalizePercentToVcp(percent, maxValue > 0 ? maxValue : 100u);
        WriteVcpAsync(displayKey, gdiDeviceName, DdcProtocol::kVcpSpeakerVolume, raw, std::move(onComplete));
    }

    void Manager::SetMuteAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        bool muted,
        WriteCallback onComplete)
    {
        uint32_t raw = muted ? DdcProtocol::kVcpMuteOn : DdcProtocol::kVcpMuteOff;
        WriteVcpAsync(displayKey, gdiDeviceName, DdcProtocol::kVcpAudioMute, raw, std::move(onComplete));
    }

    void Manager::SetInputSourceAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        uint16_t inputCode,
        WriteCallback onComplete)
    {
        WriteVcpAsync(
            displayKey,
            gdiDeviceName,
            DdcProtocol::kVcpInputSource,
            static_cast<uint32_t>(inputCode),
            std::move(onComplete));
    }

    void Manager::SetInputSourceSpecAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        DdcProtocol::DdcInputPortSpec spec,
        WriteCallback onComplete)
    {
        if (!spec.IsValid())
        {
            if (onComplete)
            {
                onComplete(false, spec.vcpOpcode, static_cast<uint32_t>(spec.value));
            }
            return;
        }
        WriteVcpAsync(
            displayKey,
            gdiDeviceName,
            spec.vcpOpcode,
            static_cast<uint32_t>(spec.value),
            std::move(onComplete));
    }

    bool Manager::SetBrightnessSyncForShutdown(
        std::wstring const& gdiDeviceName,
        int percent,
        uint32_t maxValue) noexcept
    {
        try
        {
            auto const& api = GetDxva2();
            if (!api.loaded || gdiDeviceName.empty()) return false;
            PhysicalMonitorHandles handles;
            if (!ResolveHandlesForGdi(gdiDeviceName, handles) || handles.handles.empty())
            {
                return false;
            }
            uint32_t raw = DdcProtocol::DenormalizePercentToVcp(percent, maxValue > 0 ? maxValue : 100u);
            return BroadcastSetVcp(api, handles, DdcProtocol::kVcpBrightness, raw);
        }
        catch (...)
        {
            return false;
        }
    }

    void Manager::InvalidateTopology()
    {
        std::vector<std::shared_ptr<DisplayWorker>> snapshot;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            snapshot.reserve(m_impl->workers.size());
            for (auto const& kv : m_impl->workers)
            {
                snapshot.push_back(kv.second);
            }
        }
        for (auto const& worker : snapshot)
        {
            worker->InvalidateHandles();
        }
    }

    void Manager::Shutdown()
    {
        std::unordered_map<std::wstring, std::shared_ptr<DisplayWorker>> toStop;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            if (m_impl->shutdown) return;
            m_impl->shutdown = true;
            toStop.swap(m_impl->workers);
        }
        for (auto& kv : toStop)
        {
            kv.second->Stop();
        }
    }
} // namespace DdcMonitor

#else

namespace DdcMonitor
{
    struct Manager::Impl
    {
    };

    Manager::Manager()
        : m_impl(std::make_unique<Impl>())
    {
    }

    Manager::~Manager() = default;

    bool Manager::IsDxva2Available() const noexcept
    {
        return false;
    }

    void Manager::ProbeDisplayAsync(
        std::wstring const& /*displayKey*/,
        std::wstring const& /*gdiDeviceName*/,
        std::optional<int> /*cachedBrightness*/,
        std::optional<int> /*cachedVolume*/,
        ProbeCallback onComplete)
    {
        if (onComplete)
        {
            onComplete(DdcProtocol::DdcProbeResult{});
        }
    }

    void Manager::WriteVcpAsync(
        std::wstring const& /*displayKey*/,
        std::wstring const& /*gdiDeviceName*/,
        uint8_t vcpCode,
        uint32_t rawValue,
        WriteCallback onComplete)
    {
        if (onComplete)
        {
            onComplete(false, vcpCode, rawValue);
        }
    }

    void Manager::SetBrightnessAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        int percent,
        uint32_t maxValue,
        WriteCallback onComplete)
    {
        uint32_t raw = DdcProtocol::DenormalizePercentToVcp(percent, maxValue > 0 ? maxValue : 100u);
        WriteVcpAsync(displayKey, gdiDeviceName, DdcProtocol::kVcpBrightness, raw, std::move(onComplete));
    }

    void Manager::SetContrastAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        int percent,
        uint32_t maxValue,
        WriteCallback onComplete)
    {
        uint32_t raw = DdcProtocol::DenormalizePercentToVcp(percent, maxValue > 0 ? maxValue : 100u);
        WriteVcpAsync(displayKey, gdiDeviceName, DdcProtocol::kVcpContrast, raw, std::move(onComplete));
    }

    void Manager::SetVolumeAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        int percent,
        uint32_t maxValue,
        WriteCallback onComplete)
    {
        uint32_t raw = DdcProtocol::DenormalizePercentToVcp(percent, maxValue > 0 ? maxValue : 100u);
        WriteVcpAsync(displayKey, gdiDeviceName, DdcProtocol::kVcpSpeakerVolume, raw, std::move(onComplete));
    }

    void Manager::SetMuteAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        bool muted,
        WriteCallback onComplete)
    {
        uint32_t raw = muted ? DdcProtocol::kVcpMuteOn : DdcProtocol::kVcpMuteOff;
        WriteVcpAsync(displayKey, gdiDeviceName, DdcProtocol::kVcpAudioMute, raw, std::move(onComplete));
    }

    void Manager::SetInputSourceAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        uint16_t inputCode,
        WriteCallback onComplete)
    {
        WriteVcpAsync(
            displayKey,
            gdiDeviceName,
            DdcProtocol::kVcpInputSource,
            static_cast<uint32_t>(inputCode),
            std::move(onComplete));
    }

    void Manager::SetInputSourceSpecAsync(
        std::wstring const& displayKey,
        std::wstring const& gdiDeviceName,
        DdcProtocol::DdcInputPortSpec spec,
        WriteCallback onComplete)
    {
        if (!spec.IsValid())
        {
            if (onComplete)
            {
                onComplete(false, spec.vcpOpcode, static_cast<uint32_t>(spec.value));
            }
            return;
        }
        WriteVcpAsync(
            displayKey,
            gdiDeviceName,
            spec.vcpOpcode,
            static_cast<uint32_t>(spec.value),
            std::move(onComplete));
    }

    bool Manager::SetBrightnessSyncForShutdown(
        std::wstring const& /*gdiDeviceName*/,
        int /*percent*/,
        uint32_t /*maxValue*/) noexcept
    {
        return false;
    }

    void Manager::InvalidateTopology()
    {
    }

    void Manager::Shutdown()
    {
    }
} // namespace DdcMonitor

#endif
