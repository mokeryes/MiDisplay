#include "InputHelperRuntime.h"
#include "HidKeyMap.h"

#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <wtsapi32.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <vector>

namespace MiDisplay::InputService
{
    namespace
    {
        constexpr UINT kMsgApplyPolicy = WM_APP + 1u;
        constexpr UINT kMsgEmergencyUnlock = WM_APP + 2u;
        constexpr size_t kMaxOutboundFrames = 256u;
        constexpr DWORD kDesktopPollIntervalMs = 40u;
        constexpr DWORD kHookStopTimeoutMs = 2000u;

        // HookThread 单例指针（DesktopWatcher 严格串行管理 HookThread 启停，任意时刻至多存在一个 HookThread）
        thread_local InputHelperRuntime* t_hookRuntime = nullptr;
        thread_local uint64_t t_lastKeyHookUs = 0u;
        thread_local uint64_t t_lastMouseHookUs = 0u;

        constexpr wchar_t kHookShieldClassName[] = L"MiDisplayServiceCursorShield";

        uint64_t TraceNowUs() noexcept
        {
            using namespace std::chrono;
            return static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
        }

        bool TryCheckInputDesktop(HDESK desktop, BOOL& active) noexcept
        {
            DWORD bytes = 0;
            return desktop && GetUserObjectInformationW(desktop, UOI_IO, &active, sizeof(active), &bytes)
                && bytes == sizeof(active);
        }

        uint64_t QpcNowUs(int64_t qpcFreq) noexcept
        {
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            int64_t const freq = (qpcFreq > 0) ? qpcFreq : 1'000'000LL;
            int64_t const ticks = static_cast<int64_t>(qpc.QuadPart);
            if (ticks <= 0)
            {
                return 0u;
            }
            int64_t const sec = ticks / freq;
            int64_t const rem = ticks % freq;
            int64_t const us = sec * 1'000'000LL + (rem * 1'000'000LL) / freq;
            return us > 0 ? static_cast<uint64_t>(us) : 0u;
        }

        uint64_t ComputeHookEventTimestampUs(int64_t qpcFreq, DWORD llHookTimeMs, uint64_t& lastMonoUs) noexcept
        {
            uint64_t const entryUs = QpcNowUs(qpcFreq);
            int32_t const rawDwellMs = static_cast<int32_t>(GetTickCount() - llHookTimeMs);
            uint64_t const dwellMs = (rawDwellMs > 0)
                ? static_cast<uint64_t>((std::min)(rawDwellMs, 50))
                : 0u;
            uint64_t const dwellUs = dwellMs * 1000u;
            uint64_t eventUs = (entryUs > dwellUs) ? (entryUs - dwellUs) : entryUs;
            if (eventUs < lastMonoUs)
            {
                eventUs = lastMonoUs;
            }
            lastMonoUs = eventUs;
            return eventUs;
        }

        // 鼠标按键编码（与 SoftKvmProtocol.h MouseButtonCode 1..5 严格对齐）
        constexpr int32_t kMouseBtnLeft = 1;
        constexpr int32_t kMouseBtnRight = 2;
        constexpr int32_t kMouseBtnMiddle = 3;
        constexpr int32_t kMouseBtnBack = 4;
        constexpr int32_t kMouseBtnForward = 5;

        void SafeCloseHandle(HANDLE& h) noexcept
        {
            if (h != nullptr && h != INVALID_HANDLE_VALUE)
            {
                CloseHandle(h);
            }
            h = nullptr;
        }

        HDESK OpenActiveInputDesktop() noexcept
        {
            HDESK hDesk = OpenInputDesktop(
                0,
                FALSE,
                DESKTOP_READOBJECTS
                    | DESKTOP_WRITEOBJECTS
                    | DESKTOP_HOOKCONTROL
                    | DESKTOP_JOURNALPLAYBACK
                    | DESKTOP_SWITCHDESKTOP);
            if (hDesk == nullptr)
            {
                hDesk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS);
            }
            return hDesk;
        }

        bool QueryDesktopNameUtf8(HDESK hDesk, std::string& outNameUtf8)
        {
            outNameUtf8.clear();
            if (hDesk == nullptr)
            {
                return false;
            }
            wchar_t nameBuf[128]{};
            DWORD needed = 0;
            if (GetUserObjectInformationW(
                    hDesk,
                    UOI_NAME,
                    nameBuf,
                    static_cast<DWORD>(sizeof(nameBuf) - sizeof(wchar_t)),
                    &needed) == FALSE)
            {
                return false;
            }
            nameBuf[std::size(nameBuf) - 1u] = L'\0';
            outNameUtf8 = WideToUtf8(nameBuf);
            return !outNameUtf8.empty();
        }

        bool BuildMouseButtonInput(int32_t buttonCode, bool down, INPUT& outInput) noexcept
        {
            outInput = {};
            outInput.type = INPUT_MOUSE;
            outInput.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
            switch (buttonCode)
            {
            case kMouseBtnLeft:
                outInput.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
                return true;
            case kMouseBtnRight:
                outInput.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
                return true;
            case kMouseBtnMiddle:
                outInput.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
                return true;
            case kMouseBtnBack:
                outInput.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
                outInput.mi.mouseData = XBUTTON1;
                return true;
            case kMouseBtnForward:
                outInput.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
                outInput.mi.mouseData = XBUTTON2;
                return true;
            default:
                return false;
            }
        }

        bool BuildKeyHidInput(uint16_t hidUsage, bool down, INPUT& outInput) noexcept
        {
            auto const spec = SoftKvm::HidToWin32(hidUsage);
            if (!spec.has_value())
            {
                return false;
            }
            outInput = {};
            outInput.type = INPUT_KEYBOARD;
            outInput.ki.wScan = spec->scanCode;
            outInput.ki.dwFlags = KEYEVENTF_SCANCODE
                | (spec->extended ? KEYEVENTF_EXTENDEDKEY : 0u)
                | (down ? 0u : KEYEVENTF_KEYUP);
            outInput.ki.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
            return true;
        }

        INPUT BuildAbsoluteWarpInput(int32_t screenX, int32_t screenY) noexcept
        {
            int const vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
            int const vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
            int const vw = (std::max)(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
            int const vh = (std::max)(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));

            double const denomX = static_cast<double>((std::max)(1, vw - 1));
            double const denomY = static_cast<double>((std::max)(1, vh - 1));
            double const normX = (static_cast<double>(screenX - vx) * 65535.0) / denomX;
            double const normY = (static_cast<double>(screenY - vy) * 65535.0) / denomY;

            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dx = static_cast<LONG>(std::lround(std::clamp(normX, 0.0, 65535.0)));
            in.mi.dy = static_cast<LONG>(std::lround(std::clamp(normY, 0.0, 65535.0)));
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
            in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
            return in;
        }

        UINT TimedSendInputs(
            INPUT* inputs,
            UINT count,
            int64_t qpcFreq,
            uint32_t& sendOkCount,
            uint32_t& sendFailCount,
            uint32_t& maxSendUs,
            InjectTiming* timing = nullptr) noexcept
        {
            if (inputs == nullptr || count == 0u)
            {
                return 0u;
            }
            LARGE_INTEGER t0{};
            LARGE_INTEGER t1{};
            if (timing && !timing->sendBeginUs) timing->sendBeginUs = TraceNowUs();
            QueryPerformanceCounter(&t0);
            UINT const sent = SendInput(count, inputs, sizeof(INPUT));
            QueryPerformanceCounter(&t1);
            if (timing) timing->sendEndUs = TraceNowUs();

            int64_t const deltaTicks = (t1.QuadPart > t0.QuadPart) ? (t1.QuadPart - t0.QuadPart) : 0;
            uint64_t const elapsedUs = (qpcFreq > 0)
                ? static_cast<uint64_t>((deltaTicks * 1000000LL) / qpcFreq)
                : 0ULL;
            uint32_t const clampedUs = (elapsedUs > 0xFFFFFFFFULL)
                ? 0xFFFFFFFFu
                : static_cast<uint32_t>(elapsedUs);
            if (clampedUs > maxSendUs)
            {
                maxSendUs = clampedUs;
            }

            sendOkCount += sent;
            if (sent < count)
            {
                sendFailCount += (count - sent);
            }
            return sent;
        }

        std::wstring GetCurrentModulePath()
        {
            std::wstring path(512u, L'\0');
            for (;;)
            {
                DWORD const len = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
                if (len == 0u)
                {
                    return {};
                }
                if (len < path.size() - 1u)
                {
                    path.resize(len);
                    return path;
                }
                if (path.size() >= 32768u)
                {
                    return {};
                }
                path.resize(path.size() * 2u);
            }
        }
    } // namespace

    // =========================================================================
    // 公共工具函数
    // =========================================================================

    std::wstring BuildHelperPipeName(uint32_t sessionId)
    {
        return L"\\\\.\\pipe\\MiDisplayInputService_S" + std::to_wstring(sessionId);
    }

    std::wstring BuildHelperStopEventName(uint32_t sessionId)
    {
        return L"Global\\MiDisplayInputHelperStop_S" + std::to_wstring(sessionId);
    }

    std::string WideToUtf8(std::wstring_view wide)
    {
        if (wide.empty())
        {
            return {};
        }
        int const needed = WideCharToMultiByte(
            CP_UTF8,
            0,
            wide.data(),
            static_cast<int>(wide.size()),
            nullptr,
            0,
            nullptr,
            nullptr);
        if (needed <= 0)
        {
            return {};
        }
        std::string out(static_cast<size_t>(needed), '\0');
        WideCharToMultiByte(
            CP_UTF8,
            0,
            wide.data(),
            static_cast<int>(wide.size()),
            out.data(),
            needed,
            nullptr,
            nullptr);
        return out;
    }

    std::wstring Utf8ToWide(std::string_view utf8)
    {
        if (utf8.empty())
        {
            return {};
        }
        int const needed = MultiByteToWideChar(
            CP_UTF8,
            0,
            utf8.data(),
            static_cast<int>(utf8.size()),
            nullptr,
            0);
        if (needed <= 0)
        {
            return {};
        }
        std::wstring out(static_cast<size_t>(needed), L'\0');
        MultiByteToWideChar(
            CP_UTF8,
            0,
            utf8.data(),
            static_cast<int>(utf8.size()),
            out.data(),
            needed);
        return out;
    }

    bool ReadRegistryStringValue(wchar_t const* valueName, std::wstring& outValue)
    {
        outValue.clear();
        DWORD cbData = 0;
        LSTATUS st = RegGetValueW(
            HKEY_LOCAL_MACHINE,
            kRegistrySubKey,
            valueName,
            RRF_RT_REG_SZ,
            nullptr,
            nullptr,
            &cbData);
        if (st != ERROR_SUCCESS || cbData < sizeof(wchar_t))
        {
            return false;
        }
        std::wstring buf(cbData / sizeof(wchar_t) + 1u, L'\0');
        DWORD bufBytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
        st = RegGetValueW(
            HKEY_LOCAL_MACHINE,
            kRegistrySubKey,
            valueName,
            RRF_RT_REG_SZ,
            nullptr,
            buf.data(),
            &bufBytes);
        if (st != ERROR_SUCCESS)
        {
            return false;
        }
        size_t len = bufBytes / sizeof(wchar_t);
        if (len > buf.size())
        {
            len = buf.size();
        }
        while (len > 0u && buf[len - 1u] == L'\0')
        {
            --len;
        }
        buf.resize(len);
        outValue = std::move(buf);
        return !outValue.empty();
    }

    bool ComputeFileSha256Hex(std::wstring const& filePath, std::string& outHex64)
    {
        outHex64.clear();
        HANDLE hFile = CreateFileW(
            filePath.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_SEQUENTIAL_SCAN,
            nullptr);
        if (hFile == INVALID_HANDLE_VALUE)
        {
            return false;
        }

        BCRYPT_ALG_HANDLE hAlg = nullptr;
        BCRYPT_HASH_HANDLE hHash = nullptr;
        bool ok = false;

        do
        {
            if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
            {
                break;
            }

            DWORD hashObjLen = 0;
            DWORD cbResult = 0;
            if (!BCRYPT_SUCCESS(BCryptGetProperty(
                    hAlg,
                    BCRYPT_OBJECT_LENGTH,
                    reinterpret_cast<PUCHAR>(&hashObjLen),
                    sizeof(hashObjLen),
                    &cbResult,
                    0)))
            {
                break;
            }

            DWORD hashLen = 0;
            if (!BCRYPT_SUCCESS(BCryptGetProperty(
                    hAlg,
                    BCRYPT_HASH_LENGTH,
                    reinterpret_cast<PUCHAR>(&hashLen),
                    sizeof(hashLen),
                    &cbResult,
                    0))
                || hashLen != 32u)
            {
                break;
            }

            std::vector<uint8_t> hashObj(hashObjLen);
            if (!BCRYPT_SUCCESS(BCryptCreateHash(
                    hAlg,
                    &hHash,
                    hashObj.data(),
                    hashObjLen,
                    nullptr,
                    0,
                    0)))
            {
                break;
            }

            std::vector<uint8_t> ioBuf(64u * 1024u);
            bool readOk = true;
            for (;;)
            {
                DWORD bytesRead = 0;
                if (ReadFile(hFile, ioBuf.data(), static_cast<DWORD>(ioBuf.size()), &bytesRead, nullptr) == FALSE)
                {
                    readOk = false;
                    break;
                }
                if (bytesRead == 0u)
                {
                    break;
                }
                if (!BCRYPT_SUCCESS(BCryptHashData(hHash, ioBuf.data(), bytesRead, 0)))
                {
                    readOk = false;
                    break;
                }
            }
            if (!readOk)
            {
                break;
            }

            std::array<uint8_t, 32> digest{};
            if (!BCRYPT_SUCCESS(BCryptFinishHash(hHash, digest.data(), static_cast<ULONG>(digest.size()), 0)))
            {
                break;
            }

            static constexpr char kHex[] = "0123456789abcdef";
            outHex64.resize(64u);
            for (size_t i = 0; i < digest.size(); ++i)
            {
                outHex64[i * 2u] = kHex[(digest[i] >> 4u) & 0x0Fu];
                outHex64[i * 2u + 1u] = kHex[digest[i] & 0x0Fu];
            }
            ok = true;
        } while (false);

        if (hHash != nullptr)
        {
            BCryptDestroyHash(hHash);
        }
        if (hAlg != nullptr)
        {
            BCryptCloseAlgorithmProvider(hAlg, 0);
        }
        CloseHandle(hFile);
        return ok;
    }

    // =========================================================================
    // InputHelperRuntime 生命周期
    // =========================================================================

    InputHelperRuntime::InputHelperRuntime(uint32_t sessionId, uint32_t parentPid)
        : sessionId_(sessionId)
        , parentPid_(parentPid)
    {
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) != FALSE && freq.QuadPart > 0)
        {
            qpcFreq_ = freq.QuadPart;
        }
    }

    InputHelperRuntime::~InputHelperRuntime()
    {
        RequestStop();
        if (desktopWatcherThread_.joinable())
        {
            desktopWatcherThread_.join();
        }
        if (pipeIoThread_.joinable())
        {
            pipeIoThread_.join();
        }
        if (injectThread_.joinable())
        {
            injectThread_.join();
        }
        if (hookThread_.joinable())
        {
            StopHookThreadLocked();
        }
        SafeCloseHandle(hInternalStopEvent_);
        SafeCloseHandle(hInjectWorkEvent_);
        SafeCloseHandle(hInjectAckReadyEvent_);
        SafeCloseHandle(hHookEventReadyEvent_);
        SafeCloseHandle(hDesktopChangedReadyEvent_);
        SafeCloseHandle(hHookControlEvent_);
    }

    void InputHelperRuntime::RequestStop() noexcept
    {
        stopRequested_.store(true, std::memory_order_release);
        if (hInternalStopEvent_ != nullptr)
        {
            SetEvent(hInternalStopEvent_);
        }
    }

    int InputHelperRuntime::Run()
    {
        uiAccessActive_ = QueryCurrentTokenUiAccess();

        std::wstring regShaW;
        if (ReadRegistryStringValue(kRegValInstalledSha256, regShaW) && regShaW.size() == kSha256HexBytes)
        {
            serviceSha256_ = WideToUtf8(regShaW);
        }
        else
        {
            std::wstring const selfPath = GetCurrentModulePath();
            if (!selfPath.empty())
            {
                ComputeFileSha256Hex(selfPath, serviceSha256_);
            }
        }

        // 空闲阶段严禁预先探测输入桌面或轮询 Winlogon；待已鉴权客户端连入后再按需探测
        currentDesktopKind_.store(static_cast<uint8_t>(DesktopKind::Unknown), std::memory_order_release);
        currentDesktopAttached_.store(false, std::memory_order_release);

        hInternalStopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        hInjectWorkEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hInjectAckReadyEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hHookEventReadyEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hDesktopChangedReadyEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hHookControlEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (hInternalStopEvent_ == nullptr
            || hInjectWorkEvent_ == nullptr
            || hInjectAckReadyEvent_ == nullptr
            || hHookEventReadyEvent_ == nullptr
            || hDesktopChangedReadyEvent_ == nullptr
            || hHookControlEvent_ == nullptr)
        {
            return 10;
        }

        // 外部停止事件（由 Session 0 服务持有并触发；使用 SYSTEM/Admin 受保护 DACL 防止普通用户 DoS）
        std::wstring const stopEventName = BuildHelperStopEventName(sessionId_);
        HANDLE hExternalStopEvent = OpenEventW(SYNCHRONIZE, FALSE, stopEventName.c_str());
        if (hExternalStopEvent == nullptr)
        {
            PSECURITY_DESCRIPTOR pSd = nullptr;
            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.bInheritHandle = FALSE;
            if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    L"D:P(A;;GA;;;SY)(A;;GA;;;BA)",
                    SDDL_REVISION_1,
                    &pSd,
                    nullptr) != FALSE)
            {
                sa.lpSecurityDescriptor = pSd;
            }
            hExternalStopEvent = CreateEventW(
                pSd != nullptr ? &sa : nullptr,
                TRUE,
                FALSE,
                stopEventName.c_str());
            if (pSd != nullptr)
            {
                LocalFree(pSd);
            }
        }

        HANDLE hParentProc = nullptr;
        if (parentPid_ != 0u)
        {
            hParentProc = OpenProcess(SYNCHRONIZE, FALSE, parentPid_);
        }

        // 启动三大核心工作线程
        injectThread_ = std::thread(&InputHelperRuntime::InjectThreadMain, this);
        desktopWatcherThread_ = std::thread(&InputHelperRuntime::DesktopWatcherThreadMain, this);
        pipeIoThread_ = std::thread(&InputHelperRuntime::PipeIoThreadMain, this);

        // 主线程等待：内部停止 / 服务停止事件 / 父服务进程退出
        HANDLE waitHandles[3]{};
        DWORD waitCount = 0;
        waitHandles[waitCount++] = hInternalStopEvent_;
        if (hExternalStopEvent != nullptr)
        {
            waitHandles[waitCount++] = hExternalStopEvent;
        }
        if (hParentProc != nullptr)
        {
            waitHandles[waitCount++] = hParentProc;
        }

        WaitForMultipleObjects(waitCount, waitHandles, FALSE, INFINITE);

        RequestStop();

        if (pipeIoThread_.joinable())
        {
            pipeIoThread_.join();
        }
        if (desktopWatcherThread_.joinable())
        {
            desktopWatcherThread_.join();
        }
        if (injectThread_.joinable())
        {
            injectThread_.join();
        }

        SafeCloseHandle(hExternalStopEvent);
        SafeCloseHandle(hParentProc);
        return 0;
    }

    // =========================================================================
    // 安全探测辅助
    // =========================================================================

    bool InputHelperRuntime::QueryCurrentTokenUiAccess() noexcept
    {
        HANDLE hToken = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken) == FALSE)
        {
            return false;
        }
        DWORD uiAccess = 0;
        DWORD retLen = 0;
        bool const ok = (GetTokenInformation(hToken, TokenUIAccess, &uiAccess, sizeof(uiAccess), &retLen) != FALSE)
            && (uiAccess != 0u);
        CloseHandle(hToken);
        return ok;
    }

    bool InputHelperRuntime::QuerySessionLocked(uint32_t sessionId) noexcept
    {
        LPWSTR buf = nullptr;
        DWORD bytes = 0;
        if (WTSQuerySessionInformationW(
                WTS_CURRENT_SERVER_HANDLE,
                sessionId,
                WTSSessionInfoEx,
                &buf,
                &bytes) == FALSE
            || buf == nullptr)
        {
            return false;
        }
        bool locked = false;
        if (bytes >= sizeof(WTSINFOEXW))
        {
            auto const* info = reinterpret_cast<WTSINFOEXW const*>(buf);
            if (info->Level == 1)
            {
                locked = (info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK);
            }
        }
        WTSFreeMemory(buf);
        return locked;
    }

    std::wstring InputHelperRuntime::QueryConsoleUserSidString(uint32_t sessionId)
    {
        HANDLE hUserToken = nullptr;
        if (WTSQueryUserToken(sessionId, &hUserToken) == FALSE || hUserToken == nullptr)
        {
            return L"ADMIN_FALLBACK";
        }
        DWORD needed = 0;
        GetTokenInformation(hUserToken, TokenUser, nullptr, 0, &needed);
        std::wstring sidOut = L"ADMIN_FALLBACK";
        if (needed > 0u)
        {
            std::vector<uint8_t> buf(needed);
            if (GetTokenInformation(hUserToken, TokenUser, buf.data(), needed, &needed) != FALSE)
            {
                auto const* tu = reinterpret_cast<TOKEN_USER const*>(buf.data());
                LPWSTR sidStr = nullptr;
                if (tu->User.Sid != nullptr && ConvertSidToStringSidW(tu->User.Sid, &sidStr) != FALSE && sidStr != nullptr)
                {
                    sidOut = sidStr;
                    LocalFree(sidStr);
                }
            }
        }
        CloseHandle(hUserToken);
        return sidOut;
    }

    bool InputHelperRuntime::ProbeInputDesktopName(std::string& outNameUtf8, DesktopKind& outKind) noexcept
    {
        outNameUtf8.clear();
        outKind = DesktopKind::Unknown;
        HDESK hDesk = OpenActiveInputDesktop();
        if (hDesk == nullptr)
        {
            return false;
        }
        bool const ok = QueryDesktopNameUtf8(hDesk, outNameUtf8);
        CloseDesktop(hDesk);
        outKind = ok ? ClassifyDesktopName(outNameUtf8) : DesktopKind::Unknown;
        return ok;
    }

    // =========================================================================
    // 线程 1：PipeIoThread（安全 Named Pipe 服务端 + 鉴权 + 异步全双工 I/O）
    // =========================================================================

    HANDLE InputHelperRuntime::CreateSecuredPipeInstance(std::wstring& outBoundUserSid)
    {
        outBoundUserSid = L"ADMIN_FALLBACK";

        SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
        PSID pSystemSid = nullptr;
        if (AllocateAndInitializeSid(
                &ntAuth,
                1,
                SECURITY_LOCAL_SYSTEM_RID,
                0, 0, 0, 0, 0, 0, 0,
                &pSystemSid) == FALSE)
        {
            return INVALID_HANDLE_VALUE;
        }

        HANDLE hUserToken = nullptr;
        std::vector<uint8_t> tokenUserBuf;
        PSID pClientSid = nullptr;
        PSID pAdminsSid = nullptr;

        if (WTSQueryUserToken(sessionId_, &hUserToken) != FALSE && hUserToken != nullptr)
        {
            DWORD needed = 0;
            GetTokenInformation(hUserToken, TokenUser, nullptr, 0, &needed);
            if (needed > 0u)
            {
                tokenUserBuf.resize(needed);
                if (GetTokenInformation(hUserToken, TokenUser, tokenUserBuf.data(), needed, &needed) != FALSE)
                {
                    auto const* tu = reinterpret_cast<TOKEN_USER const*>(tokenUserBuf.data());
                    if (tu->User.Sid != nullptr)
                    {
                        pClientSid = tu->User.Sid;
                        LPWSTR sidStr = nullptr;
                        if (ConvertSidToStringSidW(pClientSid, &sidStr) != FALSE && sidStr != nullptr)
                        {
                            outBoundUserSid = sidStr;
                            LocalFree(sidStr);
                        }
                    }
                }
            }
        }

        // 若锁屏无人登录，退回 SYSTEM + BUILTIN\Administrators
        if (pClientSid == nullptr)
        {
            if (AllocateAndInitializeSid(
                    &ntAuth,
                    2,
                    SECURITY_BUILTIN_DOMAIN_RID,
                    DOMAIN_ALIAS_RID_ADMINS,
                    0, 0, 0, 0, 0, 0,
                    &pAdminsSid) != FALSE)
            {
                pClientSid = pAdminsSid;
            }
        }

        EXPLICIT_ACCESSW ea[2]{};
        DWORD eaCount = 0;

        ea[eaCount].grfAccessPermissions = GENERIC_ALL;
        ea[eaCount].grfAccessMode = SET_ACCESS;
        ea[eaCount].grfInheritance = NO_INHERITANCE;
        BuildTrusteeWithSidW(&ea[eaCount].Trustee, pSystemSid);
        ++eaCount;

        if (pClientSid != nullptr)
        {
            ea[eaCount].grfAccessPermissions = GENERIC_READ | GENERIC_WRITE;
            ea[eaCount].grfAccessMode = SET_ACCESS;
            ea[eaCount].grfInheritance = NO_INHERITANCE;
            BuildTrusteeWithSidW(&ea[eaCount].Trustee, pClientSid);
            ++eaCount;
        }

        PACL pAcl = nullptr;
        HANDLE hPipe = INVALID_HANDLE_VALUE;
        if (SetEntriesInAclW(eaCount, ea, nullptr, &pAcl) == ERROR_SUCCESS && pAcl != nullptr)
        {
            SECURITY_DESCRIPTOR sd{};
            if (InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) != FALSE
                && SetSecurityDescriptorDacl(&sd, TRUE, pAcl, FALSE) != FALSE)
            {
                SECURITY_ATTRIBUTES sa{};
                sa.nLength = sizeof(sa);
                sa.lpSecurityDescriptor = &sd;
                sa.bInheritHandle = FALSE;

                std::wstring const pipeName = BuildHelperPipeName(sessionId_);
                hPipe = CreateNamedPipeW(
                    pipeName.c_str(),
                    PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                    1u,
                    65536u,
                    65536u,
                    0u,
                    &sa);
            }
            LocalFree(pAcl);
        }

        if (pAdminsSid != nullptr)
        {
            FreeSid(pAdminsSid);
        }
        if (hUserToken != nullptr)
        {
            CloseHandle(hUserToken);
        }
        FreeSid(pSystemSid);
        return hPipe;
    }

    bool InputHelperRuntime::VerifyConnectedClient(HANDLE hPipe) const
    {
        // 1. 获取对端 PID
        ULONG clientPid = 0;
        if (GetNamedPipeClientProcessId(hPipe, &clientPid) == FALSE || clientPid == 0u)
        {
            return false;
        }

        // 2. 校验对端位于同一交互式控制台会话
        DWORD clientSessionId = 0xFFFFFFFFu;
        if (ProcessIdToSessionId(clientPid, &clientSessionId) == FALSE || clientSessionId != sessionId_)
        {
            return false;
        }

        // 3. 查询客户端完整可执行映像路径
        HANDLE hClientProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, clientPid);
        if (hClientProc == nullptr)
        {
            return false;
        }

        std::wstring clientPathW(512u, L'\0');
        bool queried = false;
        for (;;)
        {
            DWORD len = static_cast<DWORD>(clientPathW.size());
            if (QueryFullProcessImageNameW(hClientProc, 0, clientPathW.data(), &len) != FALSE)
            {
                clientPathW.resize(len);
                queried = true;
                break;
            }
            if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && clientPathW.size() < 32768u)
            {
                clientPathW.resize(clientPathW.size() * 2u);
                continue;
            }
            break;
        }
        CloseHandle(hClientProc);
        if (!queried || clientPathW.empty())
        {
            return false;
        }

        // 将可能的 8.3 短路径展开为规范长路径，避免与注册表 TrustedClientExe 因短名/长名不一致误拒
        DWORD const longLen = GetLongPathNameW(clientPathW.c_str(), nullptr, 0);
        if (longLen > 0 && longLen < 32768u)
        {
            std::wstring longPathW(longLen, L'\0');
            DWORD const written = GetLongPathNameW(clientPathW.c_str(), longPathW.data(), longLen);
            if (written > 0 && written < longLen)
            {
                longPathW.resize(written);
                clientPathW = std::move(longPathW);
            }
        }

        // 4. 从 HKLM\SOFTWARE\MiDisplay\InputService\TrustedClientExe 读取白名单并严格比对（仅信任 midisplayd.exe，拒绝 MiDisplay.exe 与 midisplay.exe）
        std::wstring trustedPathW;
        if (!ReadRegistryStringValue(kRegValTrustedClientExe, trustedPathW))
        {
            return false;
        }

        std::string const clientUtf8 = WideToUtf8(clientPathW);
        std::string const trustedUtf8 = WideToUtf8(trustedPathW);
        return NormalizeAndMatchTrustedClientPath(clientUtf8, trustedUtf8);
    }

    void InputHelperRuntime::EnqueueOutboundFrame(
        std::deque<std::vector<uint8_t>>& outboundFrames,
        MessageType type,
        uint32_t seq,
        std::span<const uint8_t> payload)
    {
        uint16_t const frameFlags = (type == MessageType::HookEventBatch)
            ? kFrameFlagMicrosecondTimestamps
            : 0u;
        std::vector<uint8_t> frame;
        if (!EncodeFrame(type, seq, payload, frame, frameFlags))
        {
            return;
        }
        if (outboundFrames.size() >= kMaxOutboundFrames)
        {
            // 优先丢弃陈旧的 HookEventBatch，保护控制与 InjectAck 帧
            if (type == MessageType::HookEventBatch)
            {
                return;
            }
            outboundFrames.pop_front();
        }
        outboundFrames.push_back(std::move(frame));
    }

    bool InputHelperRuntime::HandleClientFrame(
        FrameHeader const& hdr,
        std::span<const uint8_t> payload,
        std::deque<std::vector<uint8_t>>& outboundFrames)
    {
        switch (hdr.type)
        {
        case MessageType::Hello:
        {
            HelloPayload hello{};
            if (!DecodeHello(payload, hello))
            {
                return false;
            }

            if (!currentDesktopAttached_.load(std::memory_order_acquire))
            {
                std::string deskName;
                DesktopKind deskKind = DesktopKind::Unknown;
                bool const deskOk = ProbeInputDesktopName(deskName, deskKind);
                currentDesktopKind_.store(static_cast<uint8_t>(deskKind), std::memory_order_release);
                currentDesktopAttached_.store(deskOk, std::memory_order_release);
            }

            HelloAckPayload ack{};
            ack.protocolVersion = kProtocolVersion;
            ack.helperPid = GetCurrentProcessId();
            ack.uiAccessActive = uiAccessActive_;
            ack.currentDesktopKind = static_cast<DesktopKind>(currentDesktopKind_.load(std::memory_order_acquire));
            ack.desktopAttached = currentDesktopAttached_.load(std::memory_order_acquire);
            CopyFixedString(serviceSha256_, ack.serviceSha256);
            ack.capabilityFlags = kCapInject
                | kCapInjectTiming
                | kCapHookRelay
                | kCapWinlogonDesktop
                | kCapToggleHotkey
                | (uiAccessActive_ ? kCapUiAccess : 0u);

            std::vector<uint8_t> encoded;
            if (EncodeHelloAck(ack, encoded))
            {
                EnqueueOutboundFrame(outboundFrames, MessageType::HelloAck, hdr.seq, encoded);
            }
            return true;
        }

        case MessageType::Ping:
        {
            PingPayload ping{};
            if (!DecodePing(payload, ping))
            {
                return false;
            }
            PongPayload pong{};
            pong.timestampMs = ping.timestampMs;
            std::vector<uint8_t> encoded;
            if (EncodePong(pong, encoded))
            {
                EnqueueOutboundFrame(outboundFrames, MessageType::Pong, hdr.seq, encoded);
            }
            return true;
        }

        case MessageType::InjectBatch:
        {
            uint64_t const receivedUs = (hdr.flags & kFrameFlagInjectTiming) ? TraceNowUs() : 0;
            InjectBatchPayload batch{};
            if (!DecodeInjectBatch(payload, batch))
            {
                return false;
            }
            InjectRequest req{};
            req.seq = hdr.seq;
            req.connection = connection_.load(std::memory_order_relaxed);
            req.receivedUs = receivedUs;
            if (hdr.flags & kFrameFlagPipelinedMove)
            {
                if (!IsRelativeMotionOnly(batch)) return false;
                req.moveEpoch = moveEpoch_.load(std::memory_order_acquire);
            }
            req.expectAck = true;
            req.batch = batch;
            {
                std::lock_guard<std::mutex> lock(injectMutex_);
                if (injectQueue_.size() >= 64u) return false;
                injectQueue_.push_back(std::move(req));
            }
            SetEvent(hInjectWorkEvent_);
            return true;
        }

        case MessageType::UpdateCapturePolicy:
        {
            UpdateCapturePolicyPayload policy{};
            if (!DecodeUpdateCapturePolicy(payload, policy))
            {
                return false;
            }
            bool const wantHookRelay = policy.hookRelayEnabled;
            bool const wantClip = policy.clipEnabled;
            uint16_t const policyFlags = static_cast<uint16_t>(hdr.flags & kPolicyFlagsMask);
            {
                std::lock_guard<std::mutex> lock(policyMutex_);
                if (policy.mode != latestPolicy_.mode || policy.clipEnabled != latestPolicy_.clipEnabled)
                    moveEpoch_.fetch_add(1, std::memory_order_release);
                latestPolicy_ = policy;
                latestPolicyFlags_ = policyFlags;
                latestPolicyGen_.fetch_add(1u, std::memory_order_release);
            }
            desiredHookRelayEnabled_.store(wantHookRelay, std::memory_order_release);
            SetEvent(hHookControlEvent_);

            DWORD const hookTid = hookThreadId_.load(std::memory_order_acquire);
            if (hookTid != 0u)
            {
                PostThreadMessageW(hookTid, kMsgApplyPolicy, 0, 0);
            }
            else if (!wantClip)
            {
                InjectRequest unclipReq{};
                unclipReq.isExplicitUnclipOnly = true;
                {
                    std::lock_guard<std::mutex> lock(injectMutex_);
                    injectQueue_.push_back(std::move(unclipReq));
                }
                SetEvent(hInjectWorkEvent_);
            }
            return true;
        }

        case MessageType::RequestEmergencyUnlock:
        {
            RequestEmergencyUnlockPayload unlock{};
            if (!DecodeRequestEmergencyUnlock(payload, unlock))
            {
                return false;
            }
            moveEpoch_.fetch_add(1, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(policyMutex_);
                latestPolicy_.mode = CaptureMode::Idle;
                latestPolicy_.clipEnabled = false;
                latestPolicyFlags_ = 0u;
                latestPolicyGen_.fetch_add(1u, std::memory_order_release);
            }
            emergencyUnlockPending_.store(true, std::memory_order_release);
            DWORD const hookTid = hookThreadId_.load(std::memory_order_acquire);
            if (hookTid != 0u)
            {
                PostThreadMessageW(hookTid, kMsgEmergencyUnlock, 0, 0);
            }
            InjectRequest req{};
            req.isExplicitUnclipOnly = true;
            {
                std::lock_guard<std::mutex> lock(injectMutex_);
                injectQueue_.push_back(std::move(req));
            }
            SetEvent(hInjectWorkEvent_);
            return true;
        }

        case MessageType::RequestKeyUpSweep:
        {
            RequestKeyUpSweepPayload sweep{};
            if (!DecodeRequestKeyUpSweep(payload, sweep))
            {
                return false;
            }
            moveEpoch_.fetch_add(1, std::memory_order_release);
            InjectRequest req{};
            req.batch.sessionId = sweep.sessionId;
            req.batch.opCount = 1u;
            req.batch.ops[0].kind = InjectOpKind::KeyUpSweep;
            {
                std::lock_guard<std::mutex> lock(injectMutex_);
                injectQueue_.push_back(std::move(req));
            }
            SetEvent(hInjectWorkEvent_);
            return true;
        }

        default:
            // 非法的客户端上行消息类型
            return false;
        }
    }

    void InputHelperRuntime::OnClientDisconnected()
    {
        clientConnected_.store(false, std::memory_order_release);
        connection_.fetch_add(1, std::memory_order_release);
        moveEpoch_.fetch_add(1, std::memory_order_release);
        injectDesktopDirty_.store(true, std::memory_order_release);
        currentDesktopAttached_.store(false, std::memory_order_release);

        // 1. 立即将共享捕获策略复位为 Idle（关闭钩子与光标锁定）
        {
            std::lock_guard<std::mutex> lock(policyMutex_);
            latestPolicy_ = {};
            latestPolicy_.mode = CaptureMode::Idle;
            latestPolicy_.hookRelayEnabled = false;
            latestPolicy_.clipEnabled = false;
            latestPolicyFlags_ = 0u;
            latestPolicyGen_.fetch_add(1u, std::memory_order_release);
        }
        desiredHookRelayEnabled_.store(false, std::memory_order_release);
        emergencyUnlockPending_.store(true, std::memory_order_release);

        // 2. 秒级通知 HookThread 立即 ClipCursor(nullptr)，并由 DesktopWatcher 卸载钩子
        DWORD const hookTid = hookThreadId_.load(std::memory_order_acquire);
        if (hookTid != 0u)
        {
            PostThreadMessageW(hookTid, kMsgEmergencyUnlock, 0, 0);
        }
        SetEvent(hHookControlEvent_);

        // 3. 向 InjectThread 投递强制恢复任务：在当前输入桌面 ClipCursor(nullptr) + KeyUpSweep 释放所有按键与鼠标键
        {
            std::lock_guard<std::mutex> lock(injectMutex_);
            injectQueue_.clear();
            InjectRequest recovery{};
            recovery.isRecoveryUnclipAndSweep = true;
            injectQueue_.push_back(std::move(recovery));
        }
        SetEvent(hInjectWorkEvent_);

        // 4. 清空过期出站缓冲
        hookRing_.DrainConsumer();
        {
            std::lock_guard<std::mutex> lock(injectAckMutex_);
            injectAckQueue_.clear();
        }
        {
            std::lock_guard<std::mutex> lock(desktopChangedMutex_);
            desktopChangedQueue_.clear();
        }
    }

    void InputHelperRuntime::PipeIoThreadMain()
    {
        HANDLE hConnectEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hReadEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hWriteEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (hConnectEvent == nullptr || hReadEvent == nullptr || hWriteEvent == nullptr)
        {
            SafeCloseHandle(hConnectEvent);
            SafeCloseHandle(hReadEvent);
            SafeCloseHandle(hWriteEvent);
            return;
        }

        std::vector<uint8_t> readChunk(8192u);
        std::vector<uint8_t> rxBuffer;
        rxBuffer.reserve(kMaxPayloadBytes + kFrameHeaderBytes + 4096u);

        while (!stopRequested_.load(std::memory_order_acquire))
        {
            std::wstring boundUserSid;
            HANDLE hPipe = CreateSecuredPipeInstance(boundUserSid);
            if (hPipe == INVALID_HANDLE_VALUE)
            {
                WaitForSingleObject(hInternalStopEvent_, 300u);
                continue;
            }

            // 同一管道句柄循环受理客户端连接，直到需要重建 DACL（如锁屏后用户登录）或服务停止
            while (!stopRequested_.load(std::memory_order_acquire))
            {
                ResetEvent(hConnectEvent);
                OVERLAPPED ovConnect{};
                ovConnect.hEvent = hConnectEvent;

                bool connected = false;
                bool recreatePipe = false;

                BOOL const connOk = ConnectNamedPipe(hPipe, &ovConnect);
                if (connOk != FALSE)
                {
                    connected = true;
                }
                else
                {
                    DWORD const err = GetLastError();
                    if (err == ERROR_PIPE_CONNECTED)
                    {
                        connected = true;
                    }
                    else if (err == ERROR_IO_PENDING)
                    {
                        HANDLE connectWait[2] = { hInternalStopEvent_, hConnectEvent };
                        for (;;)
                        {
                            DWORD const wr = WaitForMultipleObjects(2u, connectWait, FALSE, 1000u);
                            if (wr == WAIT_OBJECT_0)
                            {
                                CancelIoEx(hPipe, &ovConnect);
                                DWORD dummy = 0;
                                GetOverlappedResult(hPipe, &ovConnect, &dummy, TRUE);
                                ResetEvent(hConnectEvent);
                                break;
                            }
                            if (wr == WAIT_OBJECT_0 + 1u)
                            {
                                DWORD dummy = 0;
                                if (GetOverlappedResult(hPipe, &ovConnect, &dummy, FALSE) != FALSE)
                                {
                                    connected = true;
                                }
                                break;
                            }
                            if (wr == WAIT_TIMEOUT)
                            {
                                // 检测当前控制台登录用户是否发生变化（如从锁屏登录普通用户）
                                std::wstring const liveSid = QueryConsoleUserSidString(sessionId_);
                                if (liveSid != boundUserSid)
                                {
                                    CancelIoEx(hPipe, &ovConnect);
                                    DWORD dummy = 0;
                                    GetOverlappedResult(hPipe, &ovConnect, &dummy, TRUE);
                                    ResetEvent(hConnectEvent);
                                    recreatePipe = true;
                                    break;
                                }
                            }
                            else
                            {
                                CancelIoEx(hPipe, &ovConnect);
                                DWORD dummy = 0;
                                GetOverlappedResult(hPipe, &ovConnect, &dummy, TRUE);
                                ResetEvent(hConnectEvent);
                                recreatePipe = true;
                                break;
                            }
                        }
                    }
                    else
                    {
                        recreatePipe = true;
                    }
                }

                if (stopRequested_.load(std::memory_order_acquire) || recreatePipe)
                {
                    break;
                }
                if (!connected)
                {
                    continue;
                }

                // 强制四重客户端身份校验（缺一不可）
                if (!VerifyConnectedClient(hPipe))
                {
                    DisconnectNamedPipe(hPipe);
                    continue;
                }

                // 鉴权通过：进入全双工异步会话循环
                rxBuffer.clear();
                std::deque<std::vector<uint8_t>> outboundFrames;
                std::vector<uint8_t> currentWriteFrame;
                hookRing_.DrainConsumer();
                {
                    std::lock_guard<std::mutex> lock(injectAckMutex_);
                    injectAckQueue_.clear();
                }
                {
                    std::lock_guard<std::mutex> lock(desktopChangedMutex_);
                    desktopChangedQueue_.clear();
                }

                clientConnected_.store(true, std::memory_order_release);
                emergencyUnlockPending_.store(false, std::memory_order_release);
                SetEvent(hHookControlEvent_);

                OVERLAPPED ovRead{};
                ovRead.hEvent = hReadEvent;
                OVERLAPPED ovWrite{};
                ovWrite.hEvent = hWriteEvent;
                bool readPending = false;
                bool writePending = false;
                bool sessionAlive = true;

                auto processIncomingBytes = [&](size_t byteCount) -> bool {
                    rxBuffer.insert(rxBuffer.end(), readChunk.data(), readChunk.data() + byteCount);
                    size_t offset = 0;
                    while (rxBuffer.size() - offset >= kFrameHeaderBytes)
                    {
                        std::span<const uint8_t> rem(rxBuffer.data() + offset, rxBuffer.size() - offset);
                        FrameHeader hdr{};
                        if (!DecodeFrameHeader(rem, hdr, true))
                        {
                            return false;
                        }
                        size_t const frameLen = kFrameHeaderBytes + static_cast<size_t>(hdr.payloadBytes);
                        if (rem.size() < frameLen)
                        {
                            break;
                        }
                        std::span<const uint8_t> payload = rem.subspan(kFrameHeaderBytes, hdr.payloadBytes);
                        if (!HandleClientFrame(hdr, payload, outboundFrames))
                        {
                            return false;
                        }
                        offset += frameLen;
                    }
                    if (offset > 0u)
                    {
                        rxBuffer.erase(rxBuffer.begin(), rxBuffer.begin() + static_cast<std::ptrdiff_t>(offset));
                    }
                    return true;
                };

                auto pumpReads = [&]() -> bool {
                    while (!readPending && sessionAlive)
                    {
                        ResetEvent(hReadEvent);
                        ovRead = {};
                        ovRead.hEvent = hReadEvent;
                        DWORD immediateRead = 0;
                        BOOL const ok = ReadFile(
                            hPipe,
                            readChunk.data(),
                            static_cast<DWORD>(readChunk.size()),
                            nullptr,
                            &ovRead);
                        if (ok != FALSE)
                        {
                            if (GetOverlappedResult(hPipe, &ovRead, &immediateRead, FALSE) == FALSE
                                || immediateRead == 0u
                                || !processIncomingBytes(immediateRead))
                            {
                                return false;
                            }
                            // 继续读取直到挂起异步读
                            continue;
                        }
                        DWORD const err = GetLastError();
                        if (err == ERROR_IO_PENDING)
                        {
                            readPending = true;
                            return true;
                        }
                        return false;
                    }
                    return sessionAlive;
                };

                auto drainProducerQueues = [&]() {
                    // 1. 优先发送 InjectAck（受控端热路径低延迟）
                    for (;;)
                    {
                        InjectAckPayload ack{};
                        {
                            std::lock_guard<std::mutex> lock(injectAckMutex_);
                            if (injectAckQueue_.empty())
                            {
                                break;
                            }
                            ack = injectAckQueue_.front();
                            injectAckQueue_.pop_front();
                        }
                        std::vector<uint8_t> encoded;
                        if (ack.timing.receivedUs) ack.timing.replyUs = TraceNowUs();
                        if (EncodeInjectAck(ack, encoded))
                        {
                            EnqueueOutboundFrame(outboundFrames, MessageType::InjectAck, ack.seq, encoded);
                        }
                    }

                    // 2. DesktopChanged 通告
                    for (;;)
                    {
                        DesktopChangedPayload dc{};
                        {
                            std::lock_guard<std::mutex> lock(desktopChangedMutex_);
                            if (desktopChangedQueue_.empty())
                            {
                                break;
                            }
                            dc = desktopChangedQueue_.front();
                            desktopChangedQueue_.pop_front();
                        }
                        std::vector<uint8_t> encoded;
                        if (EncodeDesktopChanged(dc, encoded))
                        {
                            EnqueueOutboundFrame(outboundFrames, MessageType::DesktopChanged, 0u, encoded);
                        }
                    }

                    // 3. 批量排空 HookThread 无锁队列，每次最多 32 条打包为 HookEventBatch
                    for (;;)
                    {
                        HookEventBatchPayload batch{};
                        uint32_t const popped = hookRing_.PopBatch(batch.events.data(), kMaxHookEventsPerBatch);
                        if (popped == 0u)
                        {
                            break;
                        }
                        batch.eventCount = popped;
                        std::vector<uint8_t> encoded;
                        if (EncodeHookEventBatch(batch, encoded))
                        {
                            EnqueueOutboundFrame(outboundFrames, MessageType::HookEventBatch, 0u, encoded);
                        }
                    }
                };

                auto pumpWrites = [&]() -> bool {
                    while (!writePending && !outboundFrames.empty())
                    {
                        currentWriteFrame = std::move(outboundFrames.front());
                        outboundFrames.pop_front();
                        ResetEvent(hWriteEvent);
                        ovWrite = {};
                        ovWrite.hEvent = hWriteEvent;
                        DWORD immediateWritten = 0;
                        BOOL const ok = WriteFile(
                            hPipe,
                            currentWriteFrame.data(),
                            static_cast<DWORD>(currentWriteFrame.size()),
                            nullptr,
                            &ovWrite);
                        if (ok != FALSE)
                        {
                            if (GetOverlappedResult(hPipe, &ovWrite, &immediateWritten, FALSE) == FALSE
                                || immediateWritten != currentWriteFrame.size())
                            {
                                return false;
                            }
                            continue;
                        }
                        DWORD const err = GetLastError();
                        if (err == ERROR_IO_PENDING)
                        {
                            writePending = true;
                            return true;
                        }
                        return false;
                    }
                    return true;
                };

                sessionAlive = pumpReads();
                while (sessionAlive && !stopRequested_.load(std::memory_order_acquire))
                {
                    drainProducerQueues();
                    if (!pumpWrites())
                    {
                        sessionAlive = false;
                        break;
                    }

                    HANDLE waitHandles[6]{};
                    DWORD waitCount = 0;
                    DWORD const idxStop = waitCount;
                    waitHandles[waitCount++] = hInternalStopEvent_;
                    DWORD const idxRead = waitCount;
                    waitHandles[waitCount++] = hReadEvent;
                    DWORD const idxAck = waitCount;
                    waitHandles[waitCount++] = hInjectAckReadyEvent_;
                    DWORD const idxHook = waitCount;
                    waitHandles[waitCount++] = hHookEventReadyEvent_;
                    DWORD const idxDesk = waitCount;
                    waitHandles[waitCount++] = hDesktopChangedReadyEvent_;
                    DWORD idxWrite = 0xFFFFFFFFu;
                    if (writePending)
                    {
                        idxWrite = waitCount;
                        waitHandles[waitCount++] = hWriteEvent;
                    }

                    DWORD const wr = WaitForMultipleObjects(waitCount, waitHandles, FALSE, INFINITE);
                    if (wr == WAIT_OBJECT_0 + idxStop)
                    {
                        sessionAlive = false;
                        break;
                    }
                    if (wr == WAIT_OBJECT_0 + idxRead)
                    {
                        DWORD bytesRead = 0;
                        if (GetOverlappedResult(hPipe, &ovRead, &bytesRead, FALSE) == FALSE || bytesRead == 0u)
                        {
                            sessionAlive = false;
                            break;
                        }
                        readPending = false;
                        if (!processIncomingBytes(bytesRead) || !pumpReads())
                        {
                            sessionAlive = false;
                            break;
                        }
                    }
                    else if (writePending && wr == WAIT_OBJECT_0 + idxWrite)
                    {
                        DWORD bytesWritten = 0;
                        if (GetOverlappedResult(hPipe, &ovWrite, &bytesWritten, FALSE) == FALSE
                            || bytesWritten != currentWriteFrame.size())
                        {
                            sessionAlive = false;
                            break;
                        }
                        writePending = false;
                        ResetEvent(hWriteEvent);
                    }
                    else if (wr == WAIT_OBJECT_0 + idxAck
                        || wr == WAIT_OBJECT_0 + idxHook
                        || wr == WAIT_OBJECT_0 + idxDesk)
                    {
                        // 下一轮循环顶部排空并异步写回
                    }
                    else
                    {
                        sessionAlive = false;
                        break;
                    }
                }

                // 客户端断连或退出：取消挂起 I/O 并阻塞等待内核完成，杜绝栈上 OVERLAPPED 悬垂写回
                if (readPending || writePending)
                {
                    CancelIoEx(hPipe, nullptr);
                    DWORD dummy = 0;
                    if (readPending)
                    {
                        GetOverlappedResult(hPipe, &ovRead, &dummy, TRUE);
                        readPending = false;
                    }
                    if (writePending)
                    {
                        GetOverlappedResult(hPipe, &ovWrite, &dummy, TRUE);
                        writePending = false;
                    }
                }
                ResetEvent(hReadEvent);
                ResetEvent(hWriteEvent);
                DisconnectNamedPipe(hPipe);
                OnClientDisconnected();

                // 检查断连期间控制台用户是否发生变化
                if (QueryConsoleUserSidString(sessionId_) != boundUserSid)
                {
                    break;
                }
            }

            CloseHandle(hPipe);
        }

        SafeCloseHandle(hConnectEvent);
        SafeCloseHandle(hReadEvent);
        SafeCloseHandle(hWriteEvent);
    }

    // =========================================================================
    // 线程 2：InjectThread（THREAD_PRIORITY_HIGHEST，严格零窗口、零钩子）
    // =========================================================================

    bool InputHelperRuntime::AttachInjectThreadToCurrentInputDesktop(
        HDESK& attachedDesk,
        std::string& attachedDeskName,
        DesktopKind& attachedKind,
        bool& isAttached)
    {
        HDESK hDesk = OpenActiveInputDesktop();
        if (hDesk == nullptr)
        {
            isAttached = false;
            attachedKind = DesktopKind::Unknown;
            currentDesktopKind_.store(static_cast<uint8_t>(DesktopKind::Unknown), std::memory_order_release);
            currentDesktopAttached_.store(false, std::memory_order_release);
            return false;
        }

        std::string deskNameUtf8;
        QueryDesktopNameUtf8(hDesk, deskNameUtf8);
        DesktopKind const kind = ClassifyDesktopName(deskNameUtf8);

        bool const needReattach = !isAttached
            || injectDesktopDirty_.load(std::memory_order_acquire)
            || !AsciiEqualsIgnoreCase(deskNameUtf8, attachedDeskName);

        if (needReattach)
        {
            if (SetThreadDesktop(hDesk) != FALSE)
            {
                if (attachedDesk != nullptr && attachedDesk != hDesk)
                {
                    CloseDesktop(attachedDesk);
                }
                attachedDesk = hDesk;
                attachedDeskName = deskNameUtf8;
                attachedKind = kind;
                isAttached = true;
                injectDesktopDirty_.store(false, std::memory_order_release);
            }
            else
            {
                CloseDesktop(hDesk);
                isAttached = false;
                attachedKind = kind;
            }
        }
        else
        {
            CloseDesktop(hDesk);
            attachedKind = kind;
        }

        currentDesktopKind_.store(static_cast<uint8_t>(attachedKind), std::memory_order_release);
        currentDesktopAttached_.store(isAttached, std::memory_order_release);
        return isAttached;
    }

    void InputHelperRuntime::ExecuteKeyUpSweep(
        std::array<bool, 256>& pressedHidKeys,
        std::array<bool, 6>& pressedMouseButtons,
        uint32_t& sendOkCount,
        uint32_t& sendFailCount,
        uint32_t& maxSendUs,
        InjectTiming* timing) noexcept
    {
        std::vector<INPUT> sweepInputs;
        sweepInputs.reserve(32u);

        for (size_t hid = 0; hid < pressedHidKeys.size(); ++hid)
        {
            if (pressedHidKeys[hid])
            {
                pressedHidKeys[hid] = false;
                INPUT in{};
                if (BuildKeyHidInput(static_cast<uint16_t>(hid), false, in))
                {
                    sweepInputs.push_back(in);
                }
            }
        }

        for (int32_t btn = kMouseBtnLeft; btn <= kMouseBtnForward; ++btn)
        {
            if (pressedMouseButtons[static_cast<size_t>(btn)])
            {
                pressedMouseButtons[static_cast<size_t>(btn)] = false;
                INPUT in{};
                if (BuildMouseButtonInput(btn, false, in))
                {
                    sweepInputs.push_back(in);
                }
            }
        }

        if (!sweepInputs.empty())
        {
            TimedSendInputs(
                sweepInputs.data(),
                static_cast<UINT>(sweepInputs.size()),
                qpcFreq_,
                sendOkCount,
                sendFailCount,
                maxSendUs,
                timing);
        }
    }

    void InputHelperRuntime::InjectThreadMain()
    {
        // 严格保证零窗口、零钩子，使 SetThreadDesktop 永不返回 ERROR_BUSY
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        HDESK const hOriginalDesk = GetThreadDesktop(GetCurrentThreadId());
        HDESK hAttachedDesk = nullptr;
        std::string attachedDeskName;
        DesktopKind attachedKind = DesktopKind::Unknown;
        bool isAttached = false;

        std::array<bool, 256> pressedHidKeys{};
        std::array<bool, 6> pressedMouseButtons{};
        std::array<INPUT, kMaxInjectOpsPerBatch * 2u> inputBatch{};

        HANDLE waitHandles[2] = { hInternalStopEvent_, hInjectWorkEvent_ };

        for (;;)
        {
            InjectRequest req{};
            bool hasReq = false;
            {
                std::lock_guard<std::mutex> lock(injectMutex_);
                if (!injectQueue_.empty())
                {
                    req = std::move(injectQueue_.front());
                    injectQueue_.pop_front();
                    hasReq = true;
                }
            }

            if (!hasReq)
            {
                if (stopRequested_.load(std::memory_order_acquire))
                {
                    break;
                }
                DWORD const wr = WaitForMultipleObjects(2u, waitHandles, FALSE, INFINITE);
                if (wr == WAIT_OBJECT_0)
                {
                    break;
                }
                continue;
            }

            if (req.expectAck && req.connection != connection_.load(std::memory_order_acquire)) continue;
            InjectTiming timings{};
            auto* const timing = req.receivedUs ? &timings : nullptr;
            if (timing)
            {
                timing->receivedUs = req.receivedUs;
                timing->dequeuedUs = TraceNowUs();
            }
            // Never infer input desktop ownership from a TTL. Verify that the
            // attached Default desktop still owns input on EACH pure movement.
            // Buttons, cursor sampling, secure desktops and watcher changes
            // always take the full attachment path.
            bool const checkHandle = isAttached && attachedKind == DesktopKind::Default
                && !injectDesktopDirty_.load(std::memory_order_acquire) && IsRelativeMotionOnly(req.batch);
            BOOL active = FALSE;
            bool const verified = checkHandle && TryCheckInputDesktop(hAttachedDesk, active);
            if (!verified || !active)
            {
                if (verified && !active)
                {
                    moveEpoch_.fetch_add(1, std::memory_order_release);
                    injectDesktopDirty_.store(true, std::memory_order_release);
                }
                AttachInjectThreadToCurrentInputDesktop(hAttachedDesk, attachedDeskName, attachedKind, isAttached);
            }
            if (timing) timing->desktopUs = TraceNowUs() - timing->dequeuedUs;

            if (req.isExplicitUnclipOnly)
            {
                std::lock_guard<std::mutex> clipLock(clipDesktopMutex_);
                ::ClipCursor(nullptr);
                continue;
            }

            if (req.isRecoveryUnclipAndSweep)
            {
                {
                    std::lock_guard<std::mutex> clipLock(clipDesktopMutex_);
                    ::ClipCursor(nullptr);
                }
                uint32_t okCnt = 0;
                uint32_t failCnt = 0;
                uint32_t maxUs = 0;
                ExecuteKeyUpSweep(pressedHidKeys, pressedMouseButtons, okCnt, failCnt, maxUs);
                continue;
            }

            uint32_t sendOkCount = 0;
            uint32_t sendFailCount = 0;
            uint32_t maxSendUs = 0;
            UINT batchCount = 0;

            auto flushBatch = [&]() {
                if (batchCount == 0u)
                {
                    return;
                }
                if (req.moveEpoch && !CanExecutePipelineMove(req.moveEpoch,
                    moveEpoch_.load(std::memory_order_acquire), attachedKind, isAttached))
                {
                    sendFailCount += batchCount;
                    batchCount = 0;
                    return;
                }
                TimedSendInputs(
                    inputBatch.data(),
                    batchCount,
                    qpcFreq_,
                    sendOkCount,
                    sendFailCount,
                    maxSendUs,
                    timing);
                batchCount = 0;
            };

            uint32_t const opCount = (req.batch.opCount <= kMaxInjectOpsPerBatch)
                ? req.batch.opCount
                : kMaxInjectOpsPerBatch;

            for (uint32_t i = 0; i < opCount; ++i)
            {
                InjectOp const& op = req.batch.ops[i];
                switch (op.kind)
                {
                case InjectOpKind::MoveRelative:
                {
                    if (op.param1 == 0 && op.param2 == 0)
                    {
                        break;
                    }
                    if (batchCount >= inputBatch.size())
                    {
                        flushBatch();
                    }
                    INPUT in{};
                    in.type = INPUT_MOUSE;
                    in.mi.dx = static_cast<LONG>(op.param1);
                    in.mi.dy = static_cast<LONG>(op.param2);
                    in.mi.dwFlags = MOUSEEVENTF_MOVE;
                    in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
                    inputBatch[batchCount++] = in;
                    break;
                }

                case InjectOpKind::MoveAbsoluteWarp:
                {
                    flushBatch();
                    bool wantClip = false;
                    {
                        std::lock_guard<std::mutex> lock(policyMutex_);
                        wantClip = latestPolicy_.clipEnabled;
                    }
                    if (!wantClip)
                    {
                        std::lock_guard<std::mutex> clipLock(clipDesktopMutex_);
                        ::ClipCursor(nullptr);
                    }
                    INPUT in = BuildAbsoluteWarpInput(op.param1, op.param2);
                    (void)TimedSendInputs(
                        &in,
                        1u,
                        qpcFreq_,
                        sendOkCount,
                        sendFailCount,
                        maxSendUs,
                        timing);
                    break;
                }

                case InjectOpKind::MouseButton:
                {
                    int32_t const btn = op.param1;
                    bool const down = (op.param2 != 0) || ((op.flags & 1u) != 0u);
                    INPUT in{};
                    if (BuildMouseButtonInput(btn, down, in))
                    {
                        if (btn >= kMouseBtnLeft && btn <= kMouseBtnForward)
                        {
                            pressedMouseButtons[static_cast<size_t>(btn)] = down;
                        }
                        if (batchCount >= inputBatch.size())
                        {
                            flushBatch();
                        }
                        inputBatch[batchCount++] = in;
                    }
                    break;
                }

                case InjectOpKind::MouseWheel:
                {
                    // param2 = 垂直滚轮 (WHEEL), param1 = 水平滚轮 (HWHEEL)
                    if (op.param2 != 0)
                    {
                        if (batchCount >= inputBatch.size())
                        {
                            flushBatch();
                        }
                        INPUT in{};
                        in.type = INPUT_MOUSE;
                        in.mi.dwFlags = MOUSEEVENTF_WHEEL;
                        in.mi.mouseData = static_cast<DWORD>(op.param2);
                        in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
                        inputBatch[batchCount++] = in;
                    }
                    if (op.param1 != 0)
                    {
                        if (batchCount >= inputBatch.size())
                        {
                            flushBatch();
                        }
                        INPUT in{};
                        in.type = INPUT_MOUSE;
                        in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
                        in.mi.mouseData = static_cast<DWORD>(op.param1);
                        in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
                        inputBatch[batchCount++] = in;
                    }
                    break;
                }

                case InjectOpKind::KeyHid:
                {
                    uint16_t const hid = static_cast<uint16_t>(op.param1 & 0xFFFF);
                    bool const down = (op.param2 != 0) || ((op.flags & 1u) != 0u);
                    INPUT in{};
                    if (BuildKeyHidInput(hid, down, in))
                    {
                        if (hid < pressedHidKeys.size())
                        {
                            pressedHidKeys[hid] = down;
                        }
                        if (batchCount >= inputBatch.size())
                        {
                            flushBatch();
                        }
                        inputBatch[batchCount++] = in;
                    }
                    break;
                }

                case InjectOpKind::KeyUpSweep:
                {
                    flushBatch();
                    ExecuteKeyUpSweep(pressedHidKeys, pressedMouseButtons, sendOkCount, sendFailCount, maxSendUs, timing);
                    break;
                }
                }
            }

            flushBatch();

            if (sendFailCount > 0u)
            {
                injectDesktopDirty_.store(true, std::memory_order_release);
            }

            if (req.expectAck)
            {
                InjectAckPayload ack{};
                ack.seq = req.seq;
                ack.desktopKind = attachedKind;
                ack.desktopAttached = isAttached;
                ack.sendOkCount = sendOkCount;
                ack.sendFailCount = sendFailCount;
                ack.maxSendUs = maxSendUs;
                ack.timing = timings;

                if (req.batch.requestCursorSample)
                {
                    POINT pt{};
                    if (GetCursorPos(&pt) != FALSE)
                    {
                        ack.cursorX = static_cast<int32_t>(pt.x);
                        ack.cursorY = static_cast<int32_t>(pt.y);
                        ack.cursorOk = true;
                    }
                    else
                    {
                        ack.cursorOk = false;
                        injectDesktopDirty_.store(true, std::memory_order_release);
                    }
                }

                {
                    std::lock_guard<std::mutex> lock(injectAckMutex_);
                    if (req.connection != connection_.load(std::memory_order_acquire)) continue;
                    injectAckQueue_.push_back(ack);
                }
                SetEvent(hInjectAckReadyEvent_);
            }
        }

        // 退出收尾：仅在曾附着桌面或存在未释放按键时执行清理，空闲启停零桌面调用
        bool anyPressed = false;
        for (bool const pressed : pressedHidKeys)
        {
            if (pressed)
            {
                anyPressed = true;
                break;
            }
        }
        if (!anyPressed)
        {
            for (bool const pressed : pressedMouseButtons)
            {
                if (pressed)
                {
                    anyPressed = true;
                    break;
                }
            }
        }
        if (isAttached || anyPressed)
        {
            AttachInjectThreadToCurrentInputDesktop(hAttachedDesk, attachedDeskName, attachedKind, isAttached);
            {
                std::lock_guard<std::mutex> clipLock(clipDesktopMutex_);
                ::ClipCursor(nullptr);
            }
            uint32_t okCnt = 0;
            uint32_t failCnt = 0;
            uint32_t maxUs = 0;
            ExecuteKeyUpSweep(pressedHidKeys, pressedMouseButtons, okCnt, failCnt, maxUs);
        }

        if (hOriginalDesk != nullptr)
        {
            SetThreadDesktop(hOriginalDesk);
        }
        if (hAttachedDesk != nullptr && hAttachedDesk != hOriginalDesk)
        {
            CloseDesktop(hAttachedDesk);
        }
    }

    // =========================================================================
    // 线程 3：DesktopWatcher + 动态重建 HookThread (THREAD_PRIORITY_TIME_CRITICAL)
    // =========================================================================

    void InputHelperRuntime::StartHookThreadLocked(std::string const& expectedDesktopName)
    {
        if (hookThread_.joinable())
        {
            return;
        }
        HANDLE hStarted = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        hookAttachedDesktopName_ = expectedDesktopName;
        hookThread_ = std::thread(&InputHelperRuntime::HookThreadMain, this, hStarted);
        if (hStarted != nullptr)
        {
            HANDLE waits[2] = { hInternalStopEvent_, hStarted };
            WaitForMultipleObjects(2u, waits, FALSE, 1500u);
            CloseHandle(hStarted);
        }
    }

    void InputHelperRuntime::StopHookThreadLocked()
    {
        if (!hookThread_.joinable())
        {
            hookThreadId_.store(0u, std::memory_order_release);
            hookAttachedDesktopName_.clear();
            return;
        }

        DWORD const tid = hookThreadId_.load(std::memory_order_acquire);
        if (tid != 0u)
        {
            PostThreadMessageW(tid, WM_QUIT, 0, 0);
        }

        HANDLE const nativeHandle = static_cast<HANDLE>(hookThread_.native_handle());
        if (nativeHandle != nullptr)
        {
            DWORD const wr = WaitForSingleObject(nativeHandle, kHookStopTimeoutMs);
            if (wr == WAIT_TIMEOUT)
            {
                DWORD const retryTid = hookThreadId_.load(std::memory_order_acquire);
                if (retryTid != 0u)
                {
                    PostThreadMessageW(retryTid, WM_QUIT, 0, 0);
                }
            }
        }
        hookThread_.join();
        hookThreadId_.store(0u, std::memory_order_release);
        hookAttachedDesktopName_.clear();
        if (hookPendingCloseDesk_ != nullptr)
        {
            CloseDesktop(hookPendingCloseDesk_);
            hookPendingCloseDesk_ = nullptr;
        }
    }

    void InputHelperRuntime::DesktopWatcherThreadMain()
    {
        std::string lastDeskName;
        DesktopKind lastDeskKind = DesktopKind::Unknown;
        bool lastDeskAttached = false;
        bool lastSessionLocked = false;
        bool hasBaseline = false;

        HANDLE waitHandles[2] = { hInternalStopEvent_, hHookControlEvent_ };

        while (!stopRequested_.load(std::memory_order_acquire))
        {
            if (!clientConnected_.load(std::memory_order_acquire))
            {
                if (hookThread_.joinable())
                {
                    StopHookThreadLocked();
                }
                hasBaseline = false;
                lastDeskName.clear();
                lastDeskKind = DesktopKind::Unknown;
                lastDeskAttached = false;
                lastSessionLocked = false;

                if (stopRequested_.load(std::memory_order_acquire))
                {
                    break;
                }
                if (clientConnected_.load(std::memory_order_acquire))
                {
                    continue;
                }

                // 无已鉴权客户端时深度休眠，严禁空闲轮询 OpenInputDesktop / Winlogon
                DWORD const idleWr = WaitForMultipleObjects(2u, waitHandles, FALSE, INFINITE);
                if (idleWr == WAIT_OBJECT_0)
                {
                    break;
                }
                continue;
            }

            std::string deskName;
            DesktopKind deskKind = DesktopKind::Unknown;
            bool const deskAccessible = ProbeInputDesktopName(deskName, deskKind);
            bool const sessionLocked = QuerySessionLocked(sessionId_);

            bool const deskNameChanged = !hasBaseline || !AsciiEqualsIgnoreCase(deskName, lastDeskName);
            bool const stateChanged = deskNameChanged
                || deskKind != lastDeskKind
                || deskAccessible != lastDeskAttached
                || sessionLocked != lastSessionLocked;

            if (stateChanged)
            {
                if (hasBaseline) moveEpoch_.fetch_add(1, std::memory_order_release);
                hasBaseline = true;
                lastDeskName = deskName;
                lastDeskKind = deskKind;
                lastDeskAttached = deskAccessible;
                lastSessionLocked = sessionLocked;

                currentDesktopKind_.store(static_cast<uint8_t>(deskKind), std::memory_order_release);
                currentDesktopAttached_.store(deskAccessible, std::memory_order_release);
                injectDesktopDirty_.store(true, std::memory_order_release);

                if (clientConnected_.load(std::memory_order_acquire))
                {
                    DesktopChangedPayload dc{};
                    dc.desktopKind = deskKind;
                    dc.desktopAttached = deskAccessible;
                    dc.sessionLocked = sessionLocked;
                    {
                        std::lock_guard<std::mutex> lock(desktopChangedMutex_);
                        desktopChangedQueue_.push_back(dc);
                    }
                    SetEvent(hDesktopChangedReadyEvent_);
                }
            }

            bool const wantHooks = desiredHookRelayEnabled_.load(std::memory_order_acquire)
                && clientConnected_.load(std::memory_order_acquire);

            if (!wantHooks)
            {
                if (hookThread_.joinable())
                {
                    StopHookThreadLocked();
                }
            }
            else if (deskAccessible)
            {
                bool const hookAlive = hookThread_.joinable() && hookThreadId_.load(std::memory_order_acquire) != 0u;
                if (!hookThread_.joinable())
                {
                    StartHookThreadLocked(deskName);
                }
                else if (!hookAlive)
                {
                    // 之前的 HookThread 已异常退出，清理后重建
                    StopHookThreadLocked();
                    StartHookThreadLocked(deskName);
                }
                else if (!AsciiEqualsIgnoreCase(deskName, hookAttachedDesktopName_))
                {
                    // 桌面发生切换（如 Default <-> Winlogon）：先优雅关闭旧 HookThread，再在新桌面启动新 HookThread
                    StopHookThreadLocked();
                    StartHookThreadLocked(deskName);
                }
            }

            DWORD const wr = WaitForMultipleObjects(2u, waitHandles, FALSE, kDesktopPollIntervalMs);
            if (wr == WAIT_OBJECT_0)
            {
                break;
            }
        }

        StopHookThreadLocked();
    }

    LRESULT CALLBACK InputHelperRuntime::HookCursorShieldWndProc(
        HWND hwnd,
        UINT msg,
        WPARAM wParam,
        LPARAM lParam) noexcept
    {
        switch (msg)
        {
        case WM_SETCURSOR:
            (void)hwnd;
            (void)wParam;
            (void)lParam;
            ::SetCursor(nullptr);
            return TRUE;
        case WM_MOUSEACTIVATE:
            (void)hwnd;
            (void)wParam;
            (void)lParam;
            return MA_NOACTIVATEANDEAT;
        case WM_NCHITTEST:
            (void)hwnd;
            (void)wParam;
            (void)lParam;
            return HTCLIENT;
        default:
            return ::DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }

    void InputHelperRuntime::ShowHookShieldAtOnHookThread(int32_t cx, int32_t cy) noexcept
    {
        if (hookShieldHwnd_ != nullptr)
        {
            ::SetWindowPos(
                hookShieldHwnd_,
                HWND_TOPMOST,
                static_cast<int>(cx - 8),
                static_cast<int>(cy - 8),
                16,
                16,
                SWP_NOACTIVATE | SWP_SHOWWINDOW);
            hookShieldVisible_ = true;
        }
    }

    void InputHelperRuntime::HideHookShieldOnHookThread() noexcept
    {
        if (hookShieldHwnd_ != nullptr && hookShieldVisible_)
        {
            ::ShowWindow(hookShieldHwnd_, SW_HIDE);
            hookShieldVisible_ = false;
        }
    }

    void InputHelperRuntime::DestroyHookShieldOnHookThread() noexcept
    {
        if (hookShieldHwnd_ != nullptr)
        {
            ::DestroyWindow(hookShieldHwnd_);
            hookShieldHwnd_ = nullptr;
        }
        hookShieldVisible_ = false;
    }

    void InputHelperRuntime::ApplyLatestPolicyOnHookThread()
    {
        if (applyingPolicyOnHookThread_)
        {
            return;
        }
        struct ReentrancyGuard
        {
            bool& flag;
            ~ReentrancyGuard() noexcept { flag = false; }
        } guard{ applyingPolicyOnHookThread_ };
        applyingPolicyOnHookThread_ = true;

        for (int attempt = 0; attempt < 4; ++attempt)
        {
            UpdateCapturePolicyPayload pol{};
            uint16_t policyFlags = 0u;
            uint64_t gen = 0u;
            {
                std::lock_guard<std::mutex> lock(policyMutex_);
                pol = latestPolicy_;
                policyFlags = latestPolicyFlags_;
                gen = latestPolicyGen_.load(std::memory_order_acquire);
            }
            if (gen == hookAppliedPolicyGen_)
            {
                return;
            }

            uint16_t const effectiveFlags = static_cast<uint16_t>(policyFlags | kFrameFlagMicrosecondTimestamps);
            hookPolicyEngine_.ApplyPolicy(pol, effectiveFlags);
            hookAppliedPolicyGen_ = gen;

            if (pol.clipEnabled
                && pol.clipRect.left < pol.clipRect.right
                && pol.clipRect.top < pol.clipRect.bottom)
            {
                RECT rc{};
                rc.left = pol.clipRect.left;
                rc.top = pol.clipRect.top;
                rc.right = pol.clipRect.right;
                rc.bottom = pol.clipRect.bottom;

                // Hide-Before-Clip：锁外显示 16x16 UIAccess 光标遮罩窗，再持叶子锁二次校验代次后执行 ClipCursor
                ShowHookShieldAtOnHookThread(rc.left, rc.top);

                bool superseded = false;
                {
                    std::lock_guard<std::mutex> clipLock(clipDesktopMutex_);
                    if (latestPolicyGen_.load(std::memory_order_acquire) == gen)
                    {
                        ::ClipCursor(&rc);
                        hookClipActive_ = true;
                    }
                    else
                    {
                        superseded = true;
                    }
                }
                if (superseded)
                {
                    HideHookShieldOnHookThread();
                    continue;
                }
            }
            else
            {
                {
                    std::lock_guard<std::mutex> clipLock(clipDesktopMutex_);
                    ::ClipCursor(nullptr);
                    hookClipActive_ = false;
                }
                HideHookShieldOnHookThread();
            }

            if (latestPolicyGen_.load(std::memory_order_acquire) == hookAppliedPolicyGen_)
            {
                return;
            }
        }
    }

    void InputHelperRuntime::HookThreadMain(HANDLE startedEvent)
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

        HDESK const hOrigDesk = GetThreadDesktop(GetCurrentThreadId());

        // 强制步骤 1：在安装任何钩子或创建窗口/消息队列之前，先切换到当前输入桌面！
        HDESK hNewDesk = OpenActiveInputDesktop();
        if (hNewDesk == nullptr || SetThreadDesktop(hNewDesk) == FALSE)
        {
            if (hNewDesk != nullptr)
            {
                CloseDesktop(hNewDesk);
            }
            if (startedEvent != nullptr)
            {
                SetEvent(startedEvent);
            }
            return;
        }

        // 回写真实附着的桌面名，杜绝快速 Default <-> Winlogon 切桌面竞态导致 DesktopWatcher 失步
        std::string actualDeskName;
        if (QueryDesktopNameUtf8(hNewDesk, actualDeskName) && !actualDeskName.empty())
        {
            hookAttachedDesktopName_ = actualDeskName;
        }

        t_hookRuntime = this;
        t_lastKeyHookUs = 0u;
        t_lastMouseHookUs = 0u;
        hookPolicyEngine_.ResetToIdle();
        hookPolicyEngine_.SetPolicyFlags(kFrameFlagMicrosecondTimestamps);
        hookAppliedPolicyGen_ = 0u;
        hookClipActive_ = false;
        applyingPolicyOnHookThread_ = false;
        hookShieldHwnd_ = nullptr;
        hookShieldVisible_ = false;

        // 强制创建线程消息队列，确保 PostThreadMessageW 立即可达
        MSG msg{};
        PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);

        // 在当前输入桌面创建 HookThread 专属 16x16 UIAccess 隐形光标遮罩窗（严禁加 WS_EX_TRANSPARENT，初始隐藏）
        HINSTANCE const hInst = GetModuleHandleW(nullptr);
        {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = &InputHelperRuntime::HookCursorShieldWndProc;
            wc.hInstance = hInst;
            wc.hCursor = nullptr;
            wc.hbrBackground = nullptr;
            wc.lpszClassName = kHookShieldClassName;
            if (RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS)
            {
                HWND hShield = CreateWindowExW(
                    WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
                    kHookShieldClassName,
                    L"",
                    WS_POPUP,
                    0,
                    0,
                    16,
                    16,
                    nullptr,
                    nullptr,
                    hInst,
                    nullptr);
                if (hShield != nullptr)
                {
                    ::SetLayeredWindowAttributes(hShield, 0, 1, LWA_ALPHA);
                    hookShieldHwnd_ = hShield;
                    hookShieldVisible_ = false;
                }
            }
        }

        hookThreadId_.store(GetCurrentThreadId(), std::memory_order_release);

        HHOOK hKbHook = SetWindowsHookExW(WH_KEYBOARD_LL, &InputHelperRuntime::LowLevelKeyboardProc, hInst, 0);
        HHOOK hMouseHook = SetWindowsHookExW(WH_MOUSE_LL, &InputHelperRuntime::LowLevelMouseProc, hInst, 0);

        ApplyLatestPolicyOnHookThread();

        if (startedEvent != nullptr)
        {
            SetEvent(startedEvent);
        }

        if (hKbHook != nullptr || hMouseHook != nullptr)
        {
            BOOL gm = FALSE;
            while ((gm = GetMessageW(&msg, nullptr, 0, 0)) > 0)
            {
                if (msg.message == kMsgApplyPolicy)
                {
                    ApplyLatestPolicyOnHookThread();
                }
                else if (msg.message == kMsgEmergencyUnlock)
                {
                    emergencyUnlockPending_.store(false, std::memory_order_release);
                    hookPolicyEngine_.ResetToIdle();
                    hookPolicyEngine_.SetPolicyFlags(kFrameFlagMicrosecondTimestamps);
                    {
                        std::lock_guard<std::mutex> clipLock(clipDesktopMutex_);
                        ::ClipCursor(nullptr);
                        hookClipActive_ = false;
                    }
                    HideHookShieldOnHookThread();
                    if (latestPolicyGen_.load(std::memory_order_acquire) != hookAppliedPolicyGen_)
                    {
                        ApplyLatestPolicyOnHookThread();
                    }
                }
                else
                {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
        }

        // 优雅卸载：先摘钩子、无条件解夹、销毁遮罩窗，再切回原桌面并关闭桌面句柄，确保零 HWND/HDESK 泄漏
        if (hMouseHook != nullptr)
        {
            UnhookWindowsHookEx(hMouseHook);
        }
        if (hKbHook != nullptr)
        {
            UnhookWindowsHookEx(hKbHook);
        }
        {
            std::lock_guard<std::mutex> clipLock(clipDesktopMutex_);
            ::ClipCursor(nullptr);
            hookClipActive_ = false;
        }
        DestroyHookShieldOnHookThread();
        hookPolicyEngine_.ResetToIdle();
        applyingPolicyOnHookThread_ = false;
        hookThreadId_.store(0u, std::memory_order_release);
        t_hookRuntime = nullptr;

        if (hOrigDesk != nullptr)
        {
            SetThreadDesktop(hOrigDesk);
        }
        if (hNewDesk != nullptr && hNewDesk != hOrigDesk)
        {
            if (CloseDesktop(hNewDesk) == FALSE)
            {
                // 若线程仍短暂持有桌面引用，交由 DesktopWatcher 在 join() 后无条件释放，杜绝句柄泄漏
                hookPendingCloseDesk_ = hNewDesk;
            }
        }
    }

    LRESULT CALLBACK InputHelperRuntime::LowLevelKeyboardProc(int code, WPARAM wParam, LPARAM lParam)
    {
        if (code == HC_ACTION && lParam != 0 && t_hookRuntime != nullptr)
        {
            return t_hookRuntime->HandleKeyboardHook(code, wParam, lParam);
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    LRESULT CALLBACK InputHelperRuntime::LowLevelMouseProc(int code, WPARAM wParam, LPARAM lParam)
    {
        if (code == HC_ACTION && lParam != 0 && t_hookRuntime != nullptr)
        {
            return t_hookRuntime->HandleMouseHook(code, wParam, lParam);
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    LRESULT InputHelperRuntime::HandleKeyboardHook(int code, WPARAM wParam, LPARAM lParam) noexcept
    {
        // 严格零锁、零动态分配、零 IPC 等待（< 2 us）；仅在策略代次变化时按需同步
        if (emergencyUnlockPending_.exchange(false, std::memory_order_acq_rel))
        {
            hookPolicyEngine_.ResetToIdle();
            hookPolicyEngine_.SetPolicyFlags(kFrameFlagMicrosecondTimestamps);
            {
                std::lock_guard<std::mutex> clipLock(clipDesktopMutex_);
                ::ClipCursor(nullptr);
                hookClipActive_ = false;
            }
            HideHookShieldOnHookThread();
        }
        if (latestPolicyGen_.load(std::memory_order_acquire) != hookAppliedPolicyGen_)
        {
            ApplyLatestPolicyOnHookThread();
        }

        bool const isKeyDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        bool const isKeyUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
        if (!isKeyDown && !isKeyUp)
        {
            return CallNextHookEx(nullptr, code, wParam, lParam);
        }

        auto const& kb = *reinterpret_cast<KBDLLHOOKSTRUCT const*>(lParam);
        uint64_t const eventUs = ComputeHookEventTimestampUs(qpcFreq_, kb.time, t_lastKeyHookUs);
        RawKeyInput in{};
        in.vk = static_cast<uint16_t>(kb.vkCode & 0xFFFFu);
        in.scanCode = static_cast<uint16_t>(kb.scanCode & 0xFFFFu);
        in.isKeyDown = isKeyDown;
        in.isExtended = (kb.flags & LLKHF_EXTENDED) != 0u;
        in.isInjected = (kb.flags & LLKHF_INJECTED) != 0u;
        in.extraInfo = static_cast<uint64_t>(kb.dwExtraInfo);
        in.timestampMs = eventUs;

        HookDecision const decision = hookPolicyEngine_.OnKey(in);

        if (decision.requestLocalUnclip)
        {
            {
                std::lock_guard<std::mutex> clipLock(clipDesktopMutex_);
                ::ClipCursor(nullptr);
                hookClipActive_ = false;
            }
            HideHookShieldOnHookThread();
        }
        if (decision.emitEvent)
        {
            if (hookRing_.TryPush(decision.event))
            {
                SetEvent(hHookEventReadyEvent_);
            }
        }
        return decision.consume ? 1 : CallNextHookEx(nullptr, code, wParam, lParam);
    }

    LRESULT InputHelperRuntime::HandleMouseHook(int code, WPARAM wParam, LPARAM lParam) noexcept
    {
        // 严格零锁、零动态分配、零 IPC 等待（< 2 us）；仅在策略代次变化时按需同步
        if (emergencyUnlockPending_.exchange(false, std::memory_order_acq_rel))
        {
            hookPolicyEngine_.ResetToIdle();
            hookPolicyEngine_.SetPolicyFlags(kFrameFlagMicrosecondTimestamps);
            {
                std::lock_guard<std::mutex> clipLock(clipDesktopMutex_);
                ::ClipCursor(nullptr);
                hookClipActive_ = false;
            }
            HideHookShieldOnHookThread();
        }
        if (latestPolicyGen_.load(std::memory_order_acquire) != hookAppliedPolicyGen_)
        {
            ApplyLatestPolicyOnHookThread();
        }

        auto const& ms = *reinterpret_cast<MSLLHOOKSTRUCT const*>(lParam);
        // Preserve emergency unlock and policy changes above, but skip all
        // timestamping and routing for our own already-injected mouse data.
        if (static_cast<uint64_t>(ms.dwExtraInfo) == kSelfInjectedExtraInfo)
            return CallNextHookEx(nullptr, code, wParam, lParam);
        uint64_t const eventUs = ComputeHookEventTimestampUs(qpcFreq_, ms.time, t_lastMouseHookUs);
        RawMouseInput in{};
        in.x = static_cast<int32_t>(ms.pt.x);
        in.y = static_cast<int32_t>(ms.pt.y);
        in.isInjected = (ms.flags & LLMHF_INJECTED) != 0u;
        in.extraInfo = static_cast<uint64_t>(ms.dwExtraInfo);
        in.timestampMs = eventUs;

        switch (wParam)
        {
        case WM_MOUSEMOVE:
        {
            // 不再调用 GetCursorPos() 计算增量，避免异步 parkWarp / ClipCursor 竞态产生伪大位移
            if (hookPolicyEngine_.Mode() == CaptureMode::CrossedToPeer)
            {
                auto const& pol = hookPolicyEngine_.Policy();
                if (hookClipActive_
                    && pol.clipEnabled
                    && static_cast<int64_t>(pol.clipRect.right) == static_cast<int64_t>(pol.clipRect.left) + 1
                    && static_cast<int64_t>(pol.clipRect.bottom) == static_cast<int64_t>(pol.clipRect.top) + 1)
                {
                    in.dx = static_cast<int32_t>(static_cast<int64_t>(ms.pt.x) - static_cast<int64_t>(pol.clipRect.left));
                    in.dy = static_cast<int32_t>(static_cast<int64_t>(ms.pt.y) - static_cast<int64_t>(pol.clipRect.top));
                    in.kind = HookEventKind::MouseMoveRel;
                }
                else
                {
                    in.dx = 0;
                    in.dy = 0;
                    in.kind = HookEventKind::MouseMoveAbs;
                }
            }
            else
            {
                in.dx = 0;
                in.dy = 0;
                in.kind = HookEventKind::MouseMoveAbs;
            }
            break;
        }
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
            in.kind = HookEventKind::MouseButton;
            in.buttonOrWheel = static_cast<uint32_t>(kMouseBtnLeft);
            in.flags = (wParam == WM_LBUTTONDOWN) ? 1u : 0u;
            break;
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
            in.kind = HookEventKind::MouseButton;
            in.buttonOrWheel = static_cast<uint32_t>(kMouseBtnRight);
            in.flags = (wParam == WM_RBUTTONDOWN) ? 1u : 0u;
            break;
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
            in.kind = HookEventKind::MouseButton;
            in.buttonOrWheel = static_cast<uint32_t>(kMouseBtnMiddle);
            in.flags = (wParam == WM_MBUTTONDOWN) ? 1u : 0u;
            break;
        case WM_XBUTTONDOWN:
        case WM_XBUTTONUP:
            in.kind = HookEventKind::MouseButton;
            in.buttonOrWheel = (HIWORD(ms.mouseData) == XBUTTON2)
                ? static_cast<uint32_t>(kMouseBtnForward)
                : static_cast<uint32_t>(kMouseBtnBack);
            in.flags = (wParam == WM_XBUTTONDOWN) ? 1u : 0u;
            break;
        case WM_MOUSEWHEEL:
            in.kind = HookEventKind::MouseWheel;
            in.dy = static_cast<int32_t>(static_cast<SHORT>(HIWORD(ms.mouseData)));
            break;
        case WM_MOUSEHWHEEL:
            in.kind = HookEventKind::MouseWheel;
            in.dx = static_cast<int32_t>(static_cast<SHORT>(HIWORD(ms.mouseData)));
            break;
        default:
            return CallNextHookEx(nullptr, code, wParam, lParam);
        }

        HookDecision const decision = hookPolicyEngine_.OnMouse(in);

        if (decision.requestLocalUnclip)
        {
            {
                std::lock_guard<std::mutex> clipLock(clipDesktopMutex_);
                ::ClipCursor(nullptr);
                hookClipActive_ = false;
            }
            HideHookShieldOnHookThread();
        }
        if (decision.emitEvent)
        {
            if (hookRing_.TryPush(decision.event))
            {
                SetEvent(hHookEventReadyEvent_);
            }
        }
        return decision.consume ? 1 : CallNextHookEx(nullptr, code, wParam, lParam);
    }
} // namespace MiDisplay::InputService
