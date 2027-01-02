#include "InputServiceClient.h"
#include "InputServicePipeline.h"
#include "FirewallHelper.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32

#include "AppLogger.h"
#include "Util.h"
#include "Version.h"

#include <windows.h>
#include <bcrypt.h>
#include <combaseapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winsvc.h>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

namespace MiDisplay::InputService
{
    namespace
    {
        constexpr wchar_t kServiceName[] = L"MiDisplayInputService";
        constexpr wchar_t kServiceExeName[] = L"MiDisplayInputService.exe";
        constexpr wchar_t kServiceRegistrySubKey[] = L"SOFTWARE\\MiDisplay\\InputService";
        constexpr wchar_t kPipePrefix[] = L"\\\\.\\pipe\\MiDisplayInputService_S";
        constexpr wchar_t kProgramFilesSubDir[] = L"MiDisplayService";

        constexpr uint64_t kPingIntervalMs = 1000u;
        constexpr uint64_t kPongTimeoutMs = 1000u;
        constexpr DWORD kHandshakeTimeoutMs = 1500u;
        constexpr DWORD kElevatedProcessTimeoutMs = 30000u;
        constexpr size_t kMaxWriteQueueFrames = 64u;
        constexpr size_t kPipeReadChunkBytes = 4096u;
        constexpr std::array<DWORD, 4> kReconnectBackoffMs = { 200u, 500u, 1000u, 3000u };

        uint64_t MonotonicNowMs() noexcept
        {
            using namespace std::chrono;
            return static_cast<uint64_t>(
                duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
        }

        bool InputServiceStatusEquals(
            SoftKvm::InputServiceStatus const& a,
            SoftKvm::InputServiceStatus const& b) noexcept
        {
            return a.installed == b.installed
                && a.running == b.running
                && a.connected == b.connected
                && a.uiAccessActive == b.uiAccessActive
                && a.updateState == b.updateState
                && a.desktopKind == b.desktopKind
                && a.desktopAttached == b.desktopAttached
                && a.uipiBlockedHint == b.uipiBlockedHint;
        }

        std::wstring GetCurrentProcessExePath()
        {
            std::wstring buf(MAX_PATH, L'\0');
            for (;;)
            {
                DWORD const len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
                if (len == 0)
                {
                    return {};
                }
                if (len < buf.size() - 1u)
                {
                    buf.resize(len);
                    DWORD const longLen = GetLongPathNameW(buf.c_str(), nullptr, 0);
                    if (longLen > 0 && longLen < 32768u)
                    {
                        std::wstring longBuf(longLen, L'\0');
                        DWORD const written = GetLongPathNameW(buf.c_str(), longBuf.data(), longLen);
                        if (written > 0 && written < longLen)
                        {
                            longBuf.resize(written);
                            return longBuf;
                        }
                    }
                    return buf;
                }
                if (buf.size() >= 32768u)
                {
                    return {};
                }
                buf.resize(buf.size() * 2u);
            }
        }

        std::wstring GetBundledServiceExePath()
        {
            std::wstring const exeDir = Util::ExeDirectory();
            if (exeDir.empty())
            {
                return {};
            }
            return Util::JoinPath(exeDir, kServiceExeName);
        }

        std::wstring GetInstalledProgramFilesServiceExePath()
        {
            std::wstring programFiles;
            PWSTR knownPath = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &knownPath)) && knownPath != nullptr)
            {
                programFiles = knownPath;
                CoTaskMemFree(knownPath);
            }
            else
            {
                programFiles = Util::EnvironmentPath(L"ProgramFiles");
            }
            if (programFiles.empty())
            {
                return {};
            }
            return Util::JoinPath(Util::JoinPath(programFiles, kProgramFilesSubDir), kServiceExeName);
        }

        std::wstring GetSessionPipeName()
        {
            DWORD sessionId = 0;
            ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);
            return std::wstring(kPipePrefix) + std::to_wstring(sessionId);
        }

        std::optional<std::string> ComputeFileSha256HexBCrypt(std::wstring const& filePath)
        {
            if (filePath.empty())
            {
                return std::nullopt;
            }
            HANDLE hFile = CreateFileW(
                filePath.c_str(),
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                nullptr);
            if (hFile == INVALID_HANDLE_VALUE)
            {
                return std::nullopt;
            }

            BCRYPT_ALG_HANDLE alg = nullptr;
            BCRYPT_HASH_HANDLE hash = nullptr;
            std::optional<std::string> result;

            if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0)
            {
                if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0)
                {
                    std::vector<uint8_t> buffer(64u * 1024u);
                    bool ok = true;
                    for (;;)
                    {
                        DWORD bytesRead = 0;
                        if (ReadFile(hFile, buffer.data(), static_cast<DWORD>(buffer.size()), &bytesRead, nullptr) == FALSE)
                        {
                            ok = false;
                            break;
                        }
                        if (bytesRead == 0)
                        {
                            break;
                        }
                        if (BCryptHashData(hash, buffer.data(), bytesRead, 0) < 0)
                        {
                            ok = false;
                            break;
                        }
                    }

                    std::array<UCHAR, 32> digest{};
                    if (ok && BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) >= 0)
                    {
                        static constexpr char kHex[] = "0123456789abcdef";
                        std::string hex;
                        hex.reserve(64u);
                        for (UCHAR byte : digest)
                        {
                            hex.push_back(kHex[byte >> 4u]);
                            hex.push_back(kHex[byte & 0x0Fu]);
                        }
                        result = std::move(hex);
                    }
                    BCryptDestroyHash(hash);
                }
                BCryptCloseAlgorithmProvider(alg, 0);
            }

            CloseHandle(hFile);
            return result;
        }

        // 缓存随包 MiDisplayInputService.exe 的 SHA-256（按路径 + 文件大小 + 修改时间失效），避免频繁读盘
        std::string GetBundledServiceSha256Cached()
        {
            struct CachedHash
            {
                std::wstring path;
                ULONGLONG size{ 0 };
                ULONGLONG writeTime{ 0 };
                std::string sha256;
            };
            static std::mutex cacheMutex;
            static CachedHash cache;

            std::wstring const path = GetBundledServiceExePath();
            if (path.empty())
            {
                return {};
            }
            WIN32_FILE_ATTRIBUTE_DATA attr{};
            if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr) == FALSE
                || (attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            {
                return {};
            }
            ULONGLONG const fileSize = (static_cast<ULONGLONG>(attr.nFileSizeHigh) << 32u) | attr.nFileSizeLow;
            ULONGLONG const writeTime = (static_cast<ULONGLONG>(attr.ftLastWriteTime.dwHighDateTime) << 32u)
                | attr.ftLastWriteTime.dwLowDateTime;

            {
                std::lock_guard<std::mutex> lk(cacheMutex);
                if (!cache.sha256.empty()
                    && cache.path == path
                    && cache.size == fileSize
                    && cache.writeTime == writeTime)
                {
                    return cache.sha256;
                }
            }

            auto computed = ComputeFileSha256HexBCrypt(path);
            if (!computed.has_value())
            {
                return {};
            }

            {
                std::lock_guard<std::mutex> lk(cacheMutex);
                cache.path = path;
                cache.size = fileSize;
                cache.writeTime = writeTime;
                cache.sha256 = *computed;
            }
            return *computed;
        }

        struct ScmStateSnapshot
        {
            bool installed{ false };
            bool running{ false };
            bool startPending{ false };
        };

        ScmStateSnapshot QueryScmState() noexcept
        {
            ScmStateSnapshot snap{};
            SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
            if (scm == nullptr)
            {
                return snap;
            }
            SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_QUERY_STATUS);
            if (svc != nullptr)
            {
                snap.installed = true;
                SERVICE_STATUS_PROCESS ssp{};
                DWORD bytesNeeded = 0;
                if (QueryServiceStatusEx(
                        svc,
                        SC_STATUS_PROCESS_INFO,
                        reinterpret_cast<LPBYTE>(&ssp),
                        sizeof(ssp),
                        &bytesNeeded) != FALSE)
                {
                    snap.running = (ssp.dwCurrentState == SERVICE_RUNNING);
                    snap.startPending = (ssp.dwCurrentState == SERVICE_START_PENDING);
                }
                CloseServiceHandle(svc);
            }
            else if (GetLastError() == ERROR_ACCESS_DENIED)
            {
                snap.installed = true;
            }
            CloseServiceHandle(scm);
            return snap;
        }

        struct RegistryServiceMetadata
        {
            std::string installedSha256;
            std::string trustedClientExe;
            uint32_t protocolVersion{ kProtocolVersion };
            bool hasProtocolVersion{ false };
        };

        RegistryServiceMetadata ReadRegistryServiceMetadata()
        {
            RegistryServiceMetadata meta{};
            HKEY hKey = nullptr;
            LONG const openRes = RegOpenKeyExW(
                HKEY_LOCAL_MACHINE,
                kServiceRegistrySubKey,
                0,
                KEY_READ | KEY_WOW64_64KEY,
                &hKey);
            if (openRes != ERROR_SUCCESS || hKey == nullptr)
            {
                return meta;
            }

            wchar_t shaBuf[128]{};
            DWORD shaBytes = sizeof(shaBuf);
            DWORD valueType = 0;
            if (RegQueryValueExW(
                    hKey,
                    L"InstalledSha256",
                    nullptr,
                    &valueType,
                    reinterpret_cast<LPBYTE>(shaBuf),
                    &shaBytes) == ERROR_SUCCESS
                && (valueType == REG_SZ || valueType == REG_EXPAND_SZ)
                && shaBytes >= sizeof(wchar_t))
            {
                size_t len = (shaBytes / sizeof(wchar_t));
                while (len > 0 && shaBuf[len - 1u] == L'\0')
                {
                    --len;
                }
                meta.installedSha256 = Util::WideToUtf8(std::wstring_view(shaBuf, len));
            }

            wchar_t trustedBuf[MAX_PATH * 4]{};
            DWORD trustedBytes = sizeof(trustedBuf);
            if (RegQueryValueExW(
                    hKey,
                    L"TrustedClientExe",
                    nullptr,
                    &valueType,
                    reinterpret_cast<LPBYTE>(trustedBuf),
                    &trustedBytes) == ERROR_SUCCESS
                && (valueType == REG_SZ || valueType == REG_EXPAND_SZ)
                && trustedBytes >= sizeof(wchar_t))
            {
                size_t len = (trustedBytes / sizeof(wchar_t));
                while (len > 0 && trustedBuf[len - 1u] == L'\0')
                {
                    --len;
                }
                meta.trustedClientExe = Util::WideToUtf8(std::wstring_view(trustedBuf, len));
            }

            DWORD protoVer = 0;
            DWORD protoBytes = sizeof(protoVer);
            if (RegQueryValueExW(
                    hKey,
                    L"ProtocolVersion",
                    nullptr,
                    &valueType,
                    reinterpret_cast<LPBYTE>(&protoVer),
                    &protoBytes) == ERROR_SUCCESS
                && valueType == REG_DWORD
                && protoBytes == sizeof(protoVer))
            {
                meta.protocolVersion = static_cast<uint32_t>(protoVer);
                meta.hasProtocolVersion = true;
            }

            RegCloseKey(hKey);
            return meta;
        }

        bool RunElevatedServiceCommand(
            std::wstring const& exePath,
            std::wstring const& params,
            std::wstring* outError,
            bool* outCancelled = nullptr)
        {
            if (outCancelled) *outCancelled = false;

            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof(sei);
            sei.fMask = SEE_MASK_NOCLOSEPROCESS;
            sei.lpVerb = L"runas";
            sei.lpFile = exePath.c_str();
            sei.lpParameters = params.c_str();
            sei.nShow = SW_SHOWNORMAL;

            if (ShellExecuteExW(&sei) == FALSE)
            {
                DWORD const err = GetLastError();
                if (err == ERROR_CANCELLED && outCancelled)
                {
                    *outCancelled = true;
                }
                if (outError)
                {
                    if (err == ERROR_CANCELLED)
                    {
                        *outError = L"已取消管理员授权";
                    }
                    else
                    {
                        *outError = L"启动管理员安装进程失败 (错误码 " + std::to_wstring(err) + L")";
                    }
                }
                return false;
            }

            DWORD exitCode = 1;
            if (sei.hProcess != nullptr)
            {
                DWORD const waitRes = WaitForSingleObject(sei.hProcess, kElevatedProcessTimeoutMs);
                if (waitRes == WAIT_OBJECT_0)
                {
                    GetExitCodeProcess(sei.hProcess, &exitCode);
                }
                else
                {
                    if (outError)
                    {
                        *outError = L"等待系统输入服务操作超时";
                    }
                    CloseHandle(sei.hProcess);
                    return false;
                }
                CloseHandle(sei.hProcess);
            }

            if (exitCode != 0)
            {
                if (outError)
                {
                    *outError = L"系统输入服务配置返回非零退出码 (" + std::to_wstring(exitCode) + L")";
                }
                return false;
            }
            return true;
        }

        struct QueuedWriteFrame
        {
            MessageType type{ MessageType::Ping };
            std::vector<uint8_t> bytes;
        };
    } // namespace

    struct InputServiceClient::Impl
    {
        InputServiceClientCallbacks callbacks{};

        std::atomic<bool> running{ false };
        std::atomic<bool> stopRequested{ false };
        std::atomic<bool> refreshRequested{ false };
        std::atomic<bool> connected{ false };
        std::atomic<uint32_t> capabilityFlags{ 0 };
        std::atomic<uint32_t> nextSeq{ 1 };

        HANDLE hWakeEvent{ nullptr };
        HANDLE hWriteWakeEvent{ nullptr };
        std::thread ioThread;

        // 叶子锁 statusMutex：仅保护缓存状态与握手元数据，绝不在持锁期间调任何外部回调
        mutable std::mutex statusMutex;
        SoftKvm::InputServiceStatus cachedStatus{};
        bool uipiBlockedHint{ false };
        bool liveUiAccessActive{ false };
        DesktopKind liveDesktopKind{ DesktopKind::Unknown };
        bool liveDesktopAttached{ false };
        uint32_t liveProtocolVersion{ kProtocolVersion };
        std::string liveServiceSha256;
        bool hasIncompatibleHandshake{ false };
        uint32_t incompatibleProtocolVersion{ 0 };

        // 叶子锁 writeMutex：保护异步写队列与最新捕获策略（供断线重连后自动同步）
        std::mutex writeMutex;
        std::deque<QueuedWriteFrame> writeQueue;
        bool hasLatestPolicy{ false };
        UpdateCapturePolicyPayload latestPolicy{};
        uint16_t latestPolicyFlags{ 0u };

        // Reserve a completion slot and enqueue its bytes under one scoped
        // lock. Never invoke a callback while holding either mutex.
        std::mutex pendingAckMutex;
        std::condition_variable pendingAckCv;
        MoveAckWindow moves;
        uint32_t pendingAckSeq{ 0 };
        bool pendingAckReady{ false };
        bool pendingAckCancelled{ false };
        InjectAckPayload pendingAckPayload{};

        Impl()
        {
            hWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            hWriteWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        }

        ~Impl()
        {
            Stop();
            if (hWakeEvent != nullptr)
            {
                CloseHandle(hWakeEvent);
                hWakeEvent = nullptr;
            }
            if (hWriteWakeEvent != nullptr)
            {
                CloseHandle(hWriteWakeEvent);
                hWriteWakeEvent = nullptr;
            }
        }

        void Start(InputServiceClientCallbacks cb)
        {
            Stop();
            callbacks = std::move(cb);
            stopRequested.store(false, std::memory_order_release);
            refreshRequested.store(true, std::memory_order_release);
            running.store(true, std::memory_order_release);
            ioThread = std::thread([this] { IoThreadMain(); });
        }

        void Stop()
        {
            if (!running.exchange(false, std::memory_order_acq_rel))
            {
                if (ioThread.joinable())
                {
                    ioThread.join();
                }
                return;
            }

            if (connected.load(std::memory_order_acquire))
            {
                // 尽力在退出前请求 Helper 释放钩子与 ClipCursor，随后断开管道亦会触发服务端自愈
                UpdateCapturePolicyPayload idlePolicy{};
                idlePolicy.mode = CaptureMode::Idle;
                idlePolicy.hookRelayEnabled = false;
                idlePolicy.clipEnabled = false;
                (void)EnqueueFrame(MessageType::UpdateCapturePolicy, idlePolicy, /*coalescePolicy=*/true);
                (void)SendEmergencyUnlock(0);
            }

            stopRequested.store(true, std::memory_order_release);
            if (hWakeEvent != nullptr)
            {
                SetEvent(hWakeEvent);
            }
            if (hWriteWakeEvent != nullptr)
            {
                SetEvent(hWriteWakeEvent);
            }
            CancelPendingInjectAck();

            if (ioThread.joinable())
            {
                ioThread.join();
            }

            {
                std::lock_guard<std::mutex> lk(writeMutex);
                writeQueue.clear();
            }
            connected.store(false, std::memory_order_release);
            capabilityFlags.store(0, std::memory_order_release);
        }

        void RefreshConnection()
        {
            refreshRequested.store(true, std::memory_order_release);
            if (hWakeEvent != nullptr)
            {
                SetEvent(hWakeEvent);
            }
        }

        SoftKvm::InputServiceStatus BuildStatusSnapshotLocked(
            ScmStateSnapshot const& scm,
            RegistryServiceMetadata const& reg,
            std::string const& bundledSha,
            bool isConnectedNow) const noexcept
        {
            SoftKvm::InputServiceStatus s{};
            s.installed = scm.installed;
            s.running = scm.running;
            s.connected = isConnectedNow;
            s.uiAccessActive = isConnectedNow ? liveUiAccessActive : false;
            s.desktopKind = isConnectedNow ? static_cast<uint8_t>(liveDesktopKind) : 0u;
            s.desktopAttached = isConnectedNow ? liveDesktopAttached : false;
            s.uipiBlockedHint = isConnectedNow ? false : uipiBlockedHint;

            uint32_t effectiveProtoVer = kProtocolVersion;
            if (isConnectedNow)
            {
                effectiveProtoVer = liveProtocolVersion;
            }
            else if (hasIncompatibleHandshake)
            {
                effectiveProtoVer = incompatibleProtocolVersion;
            }
            else if (reg.hasProtocolVersion)
            {
                effectiveProtoVer = reg.protocolVersion;
            }

            std::string_view const effectiveInstalledSha = (isConnectedNow && !liveServiceSha256.empty())
                ? std::string_view(liveServiceSha256)
                : std::string_view(reg.installedSha256);

            s.updateState = static_cast<uint8_t>(ServiceVersionPolicy::EvaluateServiceVersion(
                s.installed,
                effectiveProtoVer,
                kProtocolVersion,
                effectiveInstalledSha,
                bundledSha));
            if (s.installed && !isConnectedNow && !reg.trustedClientExe.empty())
            {
                std::string normTrusted;
                if (!NormalizeTrustedClientPath(reg.trustedClientExe, normTrusted))
                {
                    s.updateState = static_cast<uint8_t>(ServiceUpdateState::IncompatibleUpdateRequired);
                }
            }
            return s;
        }

        void UpdateAndNotifyStatus(bool queryScmAndReg = true)
        {
            ScmStateSnapshot scm{};
            RegistryServiceMetadata reg{};
            std::string bundledSha;
            if (queryScmAndReg)
            {
                scm = QueryScmState();
                reg = ReadRegistryServiceMetadata();
                bundledSha = GetBundledServiceSha256Cached();
            }

            SoftKvm::InputServiceStatus nextStatus{};
            bool changed = false;
            {
                std::lock_guard<std::mutex> lk(statusMutex);
                bool const isConnectedNow = connected.load(std::memory_order_acquire);
                if (isConnectedNow)
                {
                    uipiBlockedHint = false;
                }
                if (queryScmAndReg)
                {
                    nextStatus = BuildStatusSnapshotLocked(scm, reg, bundledSha, isConnectedNow);
                }
                else
                {
                    nextStatus = cachedStatus;
                    nextStatus.connected = isConnectedNow;
                    nextStatus.uiAccessActive = isConnectedNow ? liveUiAccessActive : false;
                    nextStatus.desktopKind = isConnectedNow ? static_cast<uint8_t>(liveDesktopKind) : 0u;
                    nextStatus.desktopAttached = isConnectedNow ? liveDesktopAttached : false;
                    nextStatus.uipiBlockedHint = isConnectedNow ? false : uipiBlockedHint;
                }
                if (!InputServiceStatusEquals(cachedStatus, nextStatus))
                {
                    cachedStatus = nextStatus;
                    changed = true;
                }
            }

            if (changed && callbacks.onStatusChanged)
            {
                callbacks.onStatusChanged(nextStatus);
            }
        }

        void SetUipiBlockedHint(bool blocked)
        {
            SoftKvm::InputServiceStatus nextStatus{};
            bool changed = false;
            {
                std::lock_guard<std::mutex> lk(statusMutex);
                bool const effective = connected.load(std::memory_order_acquire) ? false : blocked;
                if (uipiBlockedHint != effective)
                {
                    uipiBlockedHint = effective;
                    cachedStatus.uipiBlockedHint = effective;
                    nextStatus = cachedStatus;
                    changed = true;
                }
            }
            if (changed && callbacks.onStatusChanged)
            {
                callbacks.onStatusChanged(nextStatus);
            }
        }

        void CancelPendingInjectAck()
        {
            std::array<MoveAckWindow::Slot, MoveAckWindow::kCapacity> cancelled;
            {
                std::lock_guard<std::mutex> lk(pendingAckMutex);
                if (!pendingAckReady) pendingAckCancelled = true;
                cancelled = moves.Cancel();
            }
            pendingAckCv.notify_all();
            for (auto& slot : cancelled)
            {
                if (slot.completion) slot.completion(InjectAckPayload{slot.seq}, false);
            }
        }

        DWORD ExpireMoves(uint64_t nowMs, DWORD waitMs)
        {
            for (;;)
            {
                MoveAckWindow::Slot expired;
                {
                    std::lock_guard<std::mutex> lock(pendingAckMutex);
                    auto const next = moves.NextDeadline();
                    if (!next) return waitMs;
                    if (next > nowMs) return static_cast<DWORD>((std::min<uint64_t>)(waitMs, next - nowMs));
                    expired = moves.ExpireOne(nowMs);
                }
                if (expired.completion) expired.completion(InjectAckPayload{expired.seq}, false);
            }
        }

        bool WaitForPendingMoves(uint32_t timeoutMs)
        {
            std::unique_lock<std::mutex> lock(pendingAckMutex);
            return pendingAckCv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                [this] { return moves.Empty(); });
        }

        template <typename TPayload>
        bool EnqueueFrame(
            MessageType type,
            TPayload const& payload,
            bool coalescePolicy = false,
            uint32_t* outSeq = nullptr,
            uint16_t frameFlags = 0u)
        {
            std::vector<uint8_t> body;
            bool encoded = false;
            if constexpr (std::is_same_v<TPayload, UpdateCapturePolicyPayload>)
            {
                encoded = EncodeUpdateCapturePolicy(payload, body);
            }
            else if constexpr (std::is_same_v<TPayload, RequestEmergencyUnlockPayload>)
            {
                encoded = EncodeRequestEmergencyUnlock(payload, body);
            }
            else if constexpr (std::is_same_v<TPayload, RequestKeyUpSweepPayload>)
            {
                encoded = EncodeRequestKeyUpSweep(payload, body);
            }
            else if constexpr (std::is_same_v<TPayload, InjectBatchPayload>)
            {
                encoded = EncodeInjectBatch(payload, body);
            }
            else if constexpr (std::is_same_v<TPayload, PingPayload>)
            {
                encoded = EncodePing(payload, body);
            }
            if (!encoded)
            {
                return false;
            }

            uint32_t const seq = nextSeq.fetch_add(1u, std::memory_order_relaxed);
            std::vector<uint8_t> frame;
            if (!EncodeFrame(type, seq, body, frame, frameFlags))
            {
                return false;
            }
            if (outSeq != nullptr)
            {
                *outSeq = seq;
            }

            {
                std::lock_guard<std::mutex> lk(writeMutex);
                if (coalescePolicy)
                {
                    // A newer policy cannot overtake a submitted move or a
                    // release sweep by replacing an earlier policy in place.
                    if (!writeQueue.empty() && writeQueue.back().type == MessageType::UpdateCapturePolicy)
                    {
                        writeQueue.back().bytes = std::move(frame);
                        if (hWriteWakeEvent != nullptr) SetEvent(hWriteWakeEvent);
                        return true;
                    }
                }
                if (writeQueue.size() >= kMaxWriteQueueFrames)
                {
                    return false;
                }
                writeQueue.push_back(QueuedWriteFrame{ type, std::move(frame) });
            }

            if (hWriteWakeEvent != nullptr)
            {
                SetEvent(hWriteWakeEvent);
            }
            return true;
        }

        uint32_t EnqueueInjection(InjectBatchPayload const& batch, bool trace,
                                  MoveAckWindow::Completion* async)
        {
            if (!connected.load(std::memory_order_acquire)) return 0;
            std::vector<uint8_t> body;
            if (!EncodeInjectBatch(batch, body)) return 0;
            uint32_t seq = nextSeq.fetch_add(1u, std::memory_order_relaxed);
            if (!seq) seq = nextSeq.fetch_add(1u, std::memory_order_relaxed);
            std::vector<uint8_t> frame;
            auto const caps = capabilityFlags.load(std::memory_order_acquire);
            if (async && !(caps & kCapInjectTiming)) return 0;
            uint16_t flags = trace && (caps & kCapInjectTiming) ? kFrameFlagInjectTiming : 0;
            if (async) flags |= kFrameFlagPipelinedMove;
            if (!EncodeFrame(MessageType::InjectBatch, seq, body, frame, flags)) return 0;
            {
                std::scoped_lock lock(writeMutex, pendingAckMutex);
                if (!connected.load(std::memory_order_acquire) || stopRequested.load(std::memory_order_acquire)
                    || writeQueue.size() >= kMaxWriteQueueFrames || pendingAckSeq
                    || caps != capabilityFlags.load(std::memory_order_acquire)) return 0;
                if (async)
                {
                    if (!moves.TryReserve(seq, batch.sessionId, MonotonicNowMs(), std::move(*async))) return 0;
                }
                else
                {
                    pendingAckSeq = seq;
                    pendingAckReady = false;
                    pendingAckCancelled = false;
                }
                writeQueue.push_back(QueuedWriteFrame{ MessageType::InjectBatch, std::move(frame) });
            }
            if (hWriteWakeEvent != nullptr) SetEvent(hWriteWakeEvent);
            return seq;
        }

        bool SubmitInjectBatch(
            InjectBatchPayload const& batch,
            InjectAckPayload& outAck,
            uint32_t timeoutMs,
            bool trace)
        {
            outAck = {};
            // Single pipe writer, single helper injection thread, FIFO ACKs.
            // The next synchronous ACK is a barrier for all earlier moves.
            uint32_t const seq = EnqueueInjection(batch, trace, nullptr);
            if (!seq) return false;
            outAck.seq = seq;

            std::unique_lock<std::mutex> ackLock(pendingAckMutex);
            bool const completed = pendingAckCv.wait_for(
                ackLock,
                std::chrono::milliseconds(timeoutMs),
                [&] { return pendingAckReady || pendingAckCancelled || stopRequested.load(std::memory_order_acquire); });

            if (completed && pendingAckReady && !pendingAckCancelled)
            {
                outAck = pendingAckPayload;
                pendingAckSeq = 0;
                pendingAckReady = false;
                return true;
            }

            if (!pendingAckCancelled) moves.MarkUnknown(seq);
            pendingAckSeq = 0;
            pendingAckReady = false;
            return false;
        }

        bool SendCapturePolicy(UpdateCapturePolicyPayload const& policy, uint16_t policyFlags = 0u)
        {
            {
                std::lock_guard<std::mutex> lk(writeMutex);
                latestPolicy = policy;
                latestPolicyFlags = policyFlags;
                hasLatestPolicy = true;
            }
            if (!connected.load(std::memory_order_acquire))
            {
                return false;
            }
            return EnqueueFrame(
                MessageType::UpdateCapturePolicy,
                policy,
                /*coalescePolicy=*/true,
                /*outSeq=*/nullptr,
                policyFlags);
        }

        bool SendEmergencyUnlock(uint32_t sessionId)
        {
            if (!connected.load(std::memory_order_acquire))
            {
                return false;
            }
            RequestEmergencyUnlockPayload payload{ sessionId };
            return EnqueueFrame(MessageType::RequestEmergencyUnlock, payload);
        }

        bool SendKeyUpSweep(uint32_t sessionId)
        {
            if (!connected.load(std::memory_order_acquire))
            {
                return false;
            }
            RequestKeyUpSweepPayload payload{ sessionId };
            return EnqueueFrame(MessageType::RequestKeyUpSweep, payload);
        }

        // 仅在 IoThread 上调用的同步重叠写辅助函数（握手期使用）
        bool WriteAllOverlapped(
            HANDLE hPipe,
            HANDLE hWriteEvent,
            uint8_t const* data,
            size_t len,
            DWORD timeoutMs)
        {
            size_t offset = 0;
            uint64_t const deadlineMs = MonotonicNowMs() + timeoutMs;
            while (offset < len)
            {
                if (stopRequested.load(std::memory_order_acquire))
                {
                    return false;
                }
                OVERLAPPED ov{};
                ov.hEvent = hWriteEvent;
                ResetEvent(hWriteEvent);
                DWORD written = 0;
                DWORD const chunk = static_cast<DWORD>(len - offset);
                BOOL const ok = WriteFile(hPipe, data + offset, chunk, &written, &ov);
                if (ok == FALSE)
                {
                    DWORD const err = GetLastError();
                    if (err != ERROR_IO_PENDING)
                    {
                        return false;
                    }
                    uint64_t const nowMs = MonotonicNowMs();
                    DWORD const remainMs = (nowMs < deadlineMs) ? static_cast<DWORD>(deadlineMs - nowMs) : 0u;
                    HANDLE const handles[2] = { hWriteEvent, hWakeEvent };
                    DWORD const waitRes = WaitForMultipleObjects(2, handles, FALSE, remainMs);
                    if (waitRes != WAIT_OBJECT_0)
                    {
                        CancelIoEx(hPipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                        return false;
                    }
                    if (GetOverlappedResult(hPipe, &ov, &written, FALSE) == FALSE)
                    {
                        return false;
                    }
                }
                if (written == 0)
                {
                    return false;
                }
                offset += written;
            }
            return true;
        }

        // 仅在 IoThread 上调用的同步重叠读帧辅助函数（握手期使用）
        bool ReadNextFrameOverlapped(
            HANDLE hPipe,
            HANDLE hReadEvent,
            std::vector<uint8_t>& rxBuf,
            FrameHeader& outHeader,
            std::vector<uint8_t>& outPayload,
            DWORD timeoutMs)
        {
            uint64_t const deadlineMs = MonotonicNowMs() + timeoutMs;
            std::array<uint8_t, kPipeReadChunkBytes> chunk{};

            for (;;)
            {
                if (rxBuf.size() >= kFrameHeaderBytes)
                {
                    FrameHeader hdr{};
                    if (!DecodeFrameHeader(
                            std::span<const uint8_t>(rxBuf.data(), kFrameHeaderBytes),
                            hdr,
                            /*requireCurrentVersion=*/false))
                    {
                        return false;
                    }
                    size_t const totalBytes = kFrameHeaderBytes + static_cast<size_t>(hdr.payloadBytes);
                    if (rxBuf.size() >= totalBytes)
                    {
                        outHeader = hdr;
                        outPayload.assign(
                            rxBuf.begin() + static_cast<ptrdiff_t>(kFrameHeaderBytes),
                            rxBuf.begin() + static_cast<ptrdiff_t>(totalBytes));
                        rxBuf.erase(rxBuf.begin(), rxBuf.begin() + static_cast<ptrdiff_t>(totalBytes));
                        return true;
                    }
                }

                if (stopRequested.load(std::memory_order_acquire))
                {
                    return false;
                }
                uint64_t const nowMs = MonotonicNowMs();
                if (nowMs >= deadlineMs)
                {
                    return false;
                }

                OVERLAPPED ov{};
                ov.hEvent = hReadEvent;
                ResetEvent(hReadEvent);
                DWORD bytesRead = 0;
                BOOL const ok = ReadFile(hPipe, chunk.data(), static_cast<DWORD>(chunk.size()), &bytesRead, &ov);
                if (ok == FALSE)
                {
                    DWORD const err = GetLastError();
                    if (err == ERROR_IO_PENDING)
                    {
                        DWORD const remainMs = static_cast<DWORD>(deadlineMs - nowMs);
                        HANDLE const handles[2] = { hReadEvent, hWakeEvent };
                        DWORD const waitRes = WaitForMultipleObjects(2, handles, FALSE, remainMs);
                        if (waitRes != WAIT_OBJECT_0)
                        {
                            CancelIoEx(hPipe, &ov);
                            DWORD dummy = 0;
                            GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                            return false;
                        }
                        if (GetOverlappedResult(hPipe, &ov, &bytesRead, FALSE) == FALSE
                            && GetLastError() != ERROR_MORE_DATA)
                        {
                            return false;
                        }
                    }
                    else if (err != ERROR_MORE_DATA)
                    {
                        return false;
                    }
                }

                if (bytesRead == 0)
                {
                    return false;
                }
                rxBuf.insert(rxBuf.end(), chunk.data(), chunk.data() + bytesRead);
            }
        }

        void HandleIncomingFrameOnIoThread(
            FrameHeader const& hdr,
            std::span<const uint8_t> payload,
            bool& pingInFlight,
            uint64_t& lastPingSentMs)
        {
            switch (hdr.type)
            {
            case MessageType::Pong:
            {
                PongPayload pong{};
                if (DecodePong(payload, pong))
                {
                    pingInFlight = false;
                    lastPingSentMs = MonotonicNowMs();
                }
                break;
            }
            case MessageType::InjectAck:
            {
                InjectAckPayload ack{};
                if (DecodeInjectAck(payload, ack) && hdr.seq && (!ack.seq || ack.seq == hdr.seq))
                {
                    ack.seq = hdr.seq;
                    ExpireMoves(MonotonicNowMs(), 0u);
                    bool desktopChanged = false;
                    {
                        std::lock_guard<std::mutex> lk(statusMutex);
                        if (liveDesktopKind != ack.desktopKind || liveDesktopAttached != ack.desktopAttached)
                        {
                            liveDesktopKind = ack.desktopKind;
                            liveDesktopAttached = ack.desktopAttached;
                            desktopChanged = true;
                        }
                    }
                    MoveAckWindow::Slot done;
                    bool late = false;
                    {
                        std::lock_guard<std::mutex> ackLock(pendingAckMutex);
                        bool const success = !ack.sendFailCount && ack.desktopAttached;
                        if (pendingAckSeq == ack.seq && !pendingAckCancelled)
                        {
                            pendingAckPayload = ack;
                            pendingAckReady = true;
                            moves.OnAck(true, success);
                        }
                        else
                        {
                            done = moves.Take(ack.seq);
                            if (done.seq) moves.OnAck(false, success);
                            else late = moves.TakeLate(ack.seq);
                        }
                    }
                    pendingAckCv.notify_all();
                    if (done.completion) done.completion(ack, true);
                    if (late && callbacks.onLateInjectAck) callbacks.onLateInjectAck(ack);
                    if (desktopChanged)
                    {
                        UpdateAndNotifyStatus(/*queryScmAndReg=*/false);
                    }
                }
                break;
            }
            case MessageType::HookEventBatch:
            {
                HookEventBatchPayload batch{};
                if (DecodeHookEventBatch(payload, batch) && batch.eventCount > 0u)
                {
                    if (callbacks.onHookEventsEx)
                    {
                        callbacks.onHookEventsEx(batch, hdr.flags);
                    }
                    else if (callbacks.onHookEvents)
                    {
                        callbacks.onHookEvents(batch);
                    }
                }
                break;
            }
            case MessageType::DesktopChanged:
            {
                DesktopChangedPayload dc{};
                if (DecodeDesktopChanged(payload, dc))
                {
                    {
                        std::lock_guard<std::mutex> lk(statusMutex);
                        liveDesktopKind = dc.desktopKind;
                        liveDesktopAttached = dc.desktopAttached;
                    }
                    UpdateAndNotifyStatus(/*queryScmAndReg=*/false);
                    if (callbacks.onDesktopChanged)
                    {
                        callbacks.onDesktopChanged(dc);
                    }
                }
                break;
            }
            default:
                break;
            }
        }

        // 在已连接管道上运行全双工重叠 I/O 循环直到断连、心跳超时、刷新卸载或 Stop()
        void RunConnectedPipeLoop(
            HANDLE hPipe,
            HANDLE hReadEvent,
            HANDLE hWriteEvent,
            std::vector<uint8_t>& rxBuf)
        {
            std::array<uint8_t, kPipeReadChunkBytes> readChunk{};
            OVERLAPPED ovRead{};
            ovRead.hEvent = hReadEvent;
            bool readPending = false;

            OVERLAPPED ovWrite{};
            ovWrite.hEvent = hWriteEvent;
            bool writePending = false;
            std::vector<uint8_t> currentWriteFrame;
            size_t currentWriteOffset = 0;

            uint64_t lastPingSentMs = MonotonicNowMs();
            uint64_t pingSentMs = 0;
            bool pingInFlight = false;
            bool alive = true;

            auto processRxBuffer = [&]() -> bool {
                while (rxBuf.size() >= kFrameHeaderBytes)
                {
                    FrameHeader hdr{};
                    if (!DecodeFrameHeader(
                            std::span<const uint8_t>(rxBuf.data(), kFrameHeaderBytes),
                            hdr,
                            /*requireCurrentVersion=*/true))
                    {
                        AppLogger::Shared().Warn(
                            "[InputServiceClient] 收到无效 IPC 帧头，主动断开并回落本机模式",
                            LogCategory::Input);
                        return false;
                    }
                    size_t const totalBytes = kFrameHeaderBytes + static_cast<size_t>(hdr.payloadBytes);
                    if (rxBuf.size() < totalBytes)
                    {
                        break;
                    }
                    std::span<const uint8_t> payloadSpan(rxBuf.data() + kFrameHeaderBytes, hdr.payloadBytes);
                    HandleIncomingFrameOnIoThread(hdr, payloadSpan, pingInFlight, lastPingSentMs);
                    rxBuf.erase(rxBuf.begin(), rxBuf.begin() + static_cast<ptrdiff_t>(totalBytes));
                }
                return true;
            };

            auto startReadIfNeeded = [&]() -> bool {
                while (!readPending && alive)
                {
                    ovRead = {};
                    ovRead.hEvent = hReadEvent;
                    ResetEvent(hReadEvent);
                    DWORD bytesRead = 0;
                    BOOL const ok = ReadFile(
                        hPipe,
                        readChunk.data(),
                        static_cast<DWORD>(readChunk.size()),
                        &bytesRead,
                        &ovRead);
                    if (ok != FALSE)
                    {
                        if (bytesRead == 0)
                        {
                            return false;
                        }
                        rxBuf.insert(rxBuf.end(), readChunk.data(), readChunk.data() + bytesRead);
                        if (!processRxBuffer())
                        {
                            return false;
                        }
                        continue;
                    }
                    DWORD const err = GetLastError();
                    if (err == ERROR_IO_PENDING)
                    {
                        readPending = true;
                        return true;
                    }
                    if (err == ERROR_MORE_DATA && bytesRead > 0)
                    {
                        rxBuf.insert(rxBuf.end(), readChunk.data(), readChunk.data() + bytesRead);
                        if (!processRxBuffer())
                        {
                            return false;
                        }
                        continue;
                    }
                    return false;
                }
                return true;
            };

            auto startWriteIfNeeded = [&]() -> bool {
                while (!writePending && alive)
                {
                    if (currentWriteOffset >= currentWriteFrame.size())
                    {
                        currentWriteFrame.clear();
                        currentWriteOffset = 0;
                        std::lock_guard<std::mutex> lk(writeMutex);
                        if (writeQueue.empty())
                        {
                            return true;
                        }
                        currentWriteFrame = std::move(writeQueue.front().bytes);
                        writeQueue.pop_front();
                    }

                    ovWrite = {};
                    ovWrite.hEvent = hWriteEvent;
                    ResetEvent(hWriteEvent);
                    DWORD written = 0;
                    DWORD const remain = static_cast<DWORD>(currentWriteFrame.size() - currentWriteOffset);
                    BOOL const ok = WriteFile(
                        hPipe,
                        currentWriteFrame.data() + currentWriteOffset,
                        remain,
                        &written,
                        &ovWrite);
                    if (ok != FALSE)
                    {
                        if (written == 0)
                        {
                            return false;
                        }
                        currentWriteOffset += written;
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

            // 先消费握手期间可能已多读入 rxBuf 的后续帧
            if (!processRxBuffer())
            {
                alive = false;
            }

            while (alive && !stopRequested.load(std::memory_order_acquire))
            {
                if (refreshRequested.exchange(false, std::memory_order_acq_rel))
                {
                    ScmStateSnapshot const scm = QueryScmState();
                    UpdateAndNotifyStatus(/*queryScmAndReg=*/true);
                    if (!scm.installed || !scm.running)
                    {
                        AppLogger::Shared().Info(
                            "[InputServiceClient] RefreshConnection 检测到服务已停止或卸载，立即断开管道",
                            LogCategory::Input);
                        break;
                    }
                }

                uint64_t const nowMs = MonotonicNowMs();
                if (pingInFlight)
                {
                    if (nowMs >= pingSentMs && (nowMs - pingSentMs) >= kPongTimeoutMs)
                    {
                        AppLogger::Shared().Warn(
                            "[InputServiceClient] 心跳 Pong 超时 (>=1000ms)，断开并无缝回落本机模式",
                            LogCategory::Input);
                        break;
                    }
                }
                else if (nowMs >= lastPingSentMs && (nowMs - lastPingSentMs) >= kPingIntervalMs)
                {
                    PingPayload ping{ nowMs };
                    if (EnqueueFrame(MessageType::Ping, ping))
                    {
                        pingInFlight = true;
                        pingSentMs = nowMs;
                    }
                }

                if (!startReadIfNeeded() || !startWriteIfNeeded())
                {
                    break;
                }

                uint64_t const afterStartMs = MonotonicNowMs();
                DWORD waitMs = static_cast<DWORD>(kPingIntervalMs);
                if (pingInFlight)
                {
                    uint64_t const elapsed = (afterStartMs >= pingSentMs) ? (afterStartMs - pingSentMs) : 0u;
                    waitMs = (elapsed >= kPongTimeoutMs) ? 0u : static_cast<DWORD>(kPongTimeoutMs - elapsed);
                }
                else
                {
                    uint64_t const elapsed = (afterStartMs >= lastPingSentMs) ? (afterStartMs - lastPingSentMs) : 0u;
                    waitMs = (elapsed >= kPingIntervalMs) ? 0u : static_cast<DWORD>(kPingIntervalMs - elapsed);
                }

                waitMs = ExpireMoves(afterStartMs, waitMs);
                HANDLE handles[4]{};
                DWORD handleCount = 0;
                DWORD const idxWake = handleCount;
                handles[handleCount++] = hWakeEvent;
                DWORD idxRead = 0xFFFFFFFFu;
                DWORD idxWrite = 0xFFFFFFFFu;
                DWORD idxWriteWake = 0xFFFFFFFFu;
                if (readPending)
                {
                    idxRead = handleCount;
                    handles[handleCount++] = hReadEvent;
                }
                if (writePending)
                {
                    idxWrite = handleCount;
                    handles[handleCount++] = hWriteEvent;
                }
                else
                {
                    idxWriteWake = handleCount;
                    handles[handleCount++] = hWriteWakeEvent;
                }

                DWORD const waitRes = WaitForMultipleObjects(handleCount, handles, FALSE, waitMs);
                if (waitRes == WAIT_FAILED)
                {
                    break;
                }
                if (waitRes == WAIT_TIMEOUT)
                {
                    continue;
                }
                DWORD const signaled = waitRes - WAIT_OBJECT_0;
                if (signaled == idxWake)
                {
                    continue;
                }
                if (signaled == idxRead)
                {
                    DWORD bytesRead = 0;
                    BOOL const resOk = GetOverlappedResult(hPipe, &ovRead, &bytesRead, FALSE);
                    DWORD const resErr = resOk ? ERROR_SUCCESS : GetLastError();
                    readPending = false;
                    if ((!resOk && resErr != ERROR_MORE_DATA) || bytesRead == 0)
                    {
                        break;
                    }
                    rxBuf.insert(rxBuf.end(), readChunk.data(), readChunk.data() + bytesRead);
                    if (!processRxBuffer())
                    {
                        break;
                    }
                }
                else if (signaled == idxWrite)
                {
                    DWORD bytesWritten = 0;
                    BOOL const resOk = GetOverlappedResult(hPipe, &ovWrite, &bytesWritten, FALSE);
                    writePending = false;
                    if (!resOk || bytesWritten == 0)
                    {
                        break;
                    }
                    currentWriteOffset += bytesWritten;
                }
                else if (signaled == idxWriteWake)
                {
                    continue;
                }
            }

            // 严格等待全部挂起重叠 I/O 取消完成，防止关闭句柄后内核仍写回栈上 OVERLAPPED
            if (readPending || writePending)
            {
                CancelIoEx(hPipe, nullptr);
                DWORD dummy = 0;
                if (readPending)
                {
                    GetOverlappedResult(hPipe, &ovRead, &dummy, TRUE);
                }
                if (writePending)
                {
                    GetOverlappedResult(hPipe, &ovWrite, &dummy, TRUE);
                }
            }
        }

        void IoThreadMain()
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

            HANDLE hReadEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            HANDLE hWriteEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (hReadEvent == nullptr || hWriteEvent == nullptr)
            {
                if (hReadEvent != nullptr) CloseHandle(hReadEvent);
                if (hWriteEvent != nullptr) CloseHandle(hWriteEvent);
                return;
            }

            size_t backoffIndex = 0;

            while (!stopRequested.load(std::memory_order_acquire))
            {
                if (refreshRequested.exchange(false, std::memory_order_acq_rel))
                {
                    backoffIndex = 0;
                    std::lock_guard<std::mutex> lk(statusMutex);
                    hasIncompatibleHandshake = false;
                    incompatibleProtocolVersion = 0;
                }

                ScmStateSnapshot const scm = QueryScmState();
                UpdateAndNotifyStatus(/*queryScmAndReg=*/true);

                // 零空耗核心红线：未安装服务时彻底休眠等待 RefreshConnection() / Stop()，0 轮询！
                if (!scm.installed)
                {
                    backoffIndex = 0;
                    WaitForSingleObject(hWakeEvent, INFINITE);
                    continue;
                }

                // 服务已安装但尚未运行：以退避间隔等待（不猛打 CreateFileW 管道）
                if (!scm.running && !scm.startPending)
                {
                    DWORD const delayMs = kReconnectBackoffMs[(std::min)(backoffIndex, kReconnectBackoffMs.size() - 1u)];
                    if (backoffIndex + 1u < kReconnectBackoffMs.size())
                    {
                        ++backoffIndex;
                    }
                    WaitForSingleObject(hWakeEvent, delayMs);
                    continue;
                }

                std::wstring const pipeName = GetSessionPipeName();
                HANDLE hPipe = CreateFileW(
                    pipeName.c_str(),
                    GENERIC_READ | GENERIC_WRITE,
                    0,
                    nullptr,
                    OPEN_EXISTING,
                    FILE_FLAG_OVERLAPPED,
                    nullptr);
                if (hPipe == INVALID_HANDLE_VALUE)
                {
                    DWORD const err = GetLastError();
                    if (err == ERROR_PIPE_BUSY)
                    {
                        WaitNamedPipeW(pipeName.c_str(), 100u);
                    }
                    DWORD const delayMs = kReconnectBackoffMs[(std::min)(backoffIndex, kReconnectBackoffMs.size() - 1u)];
                    if (backoffIndex + 1u < kReconnectBackoffMs.size())
                    {
                        ++backoffIndex;
                    }
                    WaitForSingleObject(hWakeEvent, delayMs);
                    continue;
                }

                // 强制字节读模式（与显式长度前缀二进制帧协议完全匹配）
                DWORD pipeMode = PIPE_READMODE_BYTE;
                SetNamedPipeHandleState(hPipe, &pipeMode, nullptr, nullptr);

                // 1. 立即发送 Hello 并校验 HelloAck
                HelloPayload hello{};
                hello.clientPid = static_cast<uint32_t>(GetCurrentProcessId());
                CopyFixedString(MIDISPLAY_VERSION_STR, hello.clientVersion);
                hello.role = ClientRole::Bidirectional;

                std::vector<uint8_t> helloBody;
                std::vector<uint8_t> helloFrame;
                bool handshakeOk = false;
                bool incompatibleVersion = false;
                HelloAckPayload ack{};
                std::vector<uint8_t> rxBuf;

                if (EncodeHello(hello, helloBody)
                    && EncodeFrame(MessageType::Hello, nextSeq.fetch_add(1u, std::memory_order_relaxed), helloBody, helloFrame)
                    && WriteAllOverlapped(hPipe, hWriteEvent, helloFrame.data(), helloFrame.size(), kHandshakeTimeoutMs))
                {
                    FrameHeader ackHdr{};
                    std::vector<uint8_t> ackPayload;
                    if (ReadNextFrameOverlapped(hPipe, hReadEvent, rxBuf, ackHdr, ackPayload, kHandshakeTimeoutMs)
                        && ackHdr.type == MessageType::HelloAck
                        && DecodeHelloAck(ackPayload, ack))
                    {
                        if (ack.protocolVersion == kProtocolVersion)
                        {
                            handshakeOk = true;
                        }
                        else
                        {
                            incompatibleVersion = true;
                            AppLogger::Shared().Warn(
                                "[InputServiceClient] 服务协议版本不兼容: server="
                                + std::to_string(ack.protocolVersion)
                                + " expected=" + std::to_string(kProtocolVersion)
                                + "，请更新系统输入服务",
                                LogCategory::Input);
                        }
                    }
                }

                if (!handshakeOk)
                {
                    CloseHandle(hPipe);
                    if (incompatibleVersion)
                    {
                        {
                            std::lock_guard<std::mutex> lk(statusMutex);
                            hasIncompatibleHandshake = true;
                            incompatibleProtocolVersion = ack.protocolVersion;
                        }
                        UpdateAndNotifyStatus(/*queryScmAndReg=*/true);
                        // 协议版本不兼容时不高频重连，等待用户点击「更新服务」触发 RefreshConnection()
                        WaitForSingleObject(hWakeEvent, INFINITE);
                        continue;
                    }
                    DWORD const delayMs = kReconnectBackoffMs[(std::min)(backoffIndex, kReconnectBackoffMs.size() - 1u)];
                    if (backoffIndex + 1u < kReconnectBackoffMs.size())
                    {
                        ++backoffIndex;
                    }
                    WaitForSingleObject(hWakeEvent, delayMs);
                    continue;
                }

                // 2. 握手成功：记录服务能力、重置退避并补发最新捕获策略
                backoffIndex = 0;
                {
                    std::lock_guard<std::mutex> lk(statusMutex);
                    liveUiAccessActive = ack.uiAccessActive;
                    liveDesktopKind = ack.currentDesktopKind;
                    liveDesktopAttached = ack.desktopAttached;
                    liveProtocolVersion = ack.protocolVersion;
                    liveServiceSha256 = std::string(ReadFixedStringView(ack.serviceSha256));
                    hasIncompatibleHandshake = false;
                    incompatibleProtocolVersion = 0;
                    uipiBlockedHint = false;
                }
                capabilityFlags.store(ack.capabilityFlags, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lk(writeMutex);
                    writeQueue.clear();
                }
                connected.store(true, std::memory_order_release);

                // 重连成功后立即回放最新捕获策略给 Helper
                std::optional<UpdateCapturePolicyPayload> replayPolicy;
                uint16_t replayFlags = 0u;
                {
                    std::lock_guard<std::mutex> lk(writeMutex);
                    if (hasLatestPolicy)
                    {
                        replayPolicy = latestPolicy;
                        replayFlags = latestPolicyFlags;
                    }
                }
                if (replayPolicy.has_value())
                {
                    (void)EnqueueFrame(
                        MessageType::UpdateCapturePolicy,
                        *replayPolicy,
                        /*coalescePolicy=*/true,
                        /*outSeq=*/nullptr,
                        replayFlags);
                }

                AppLogger::Shared().Info(
                    "[InputServiceClient] 已连接系统输入服务助手 helperPid=" + std::to_string(ack.helperPid)
                    + " uiAccess=" + (ack.uiAccessActive ? "1" : "0")
                    + " desktop=" + std::to_string(static_cast<unsigned>(ack.currentDesktopKind))
                    + " attached=" + (ack.desktopAttached ? "1" : "0")
                    + " caps=" + std::to_string(ack.capabilityFlags),
                    LogCategory::Input);

                UpdateAndNotifyStatus(/*queryScmAndReg=*/true);

                // 3. 进入全双工 I/O 主循环
                RunConnectedPipeLoop(hPipe, hReadEvent, hWriteEvent, rxBuf);

                // 4. 断开清理与即时唤醒等待中的注入线程
                connected.store(false, std::memory_order_release);
                capabilityFlags.store(0, std::memory_order_release);
                CancelPendingInjectAck();
                {
                    std::lock_guard<std::mutex> lk(writeMutex);
                    writeQueue.clear();
                }
                CloseHandle(hPipe);
                UpdateAndNotifyStatus(/*queryScmAndReg=*/true);

                if (!stopRequested.load(std::memory_order_acquire))
                {
                    AppLogger::Shared().Info(
                        "[InputServiceClient] 系统输入服务管道已断开，已回落本机模式",
                        LogCategory::Input);
                    DWORD const delayMs = kReconnectBackoffMs[(std::min)(backoffIndex, kReconnectBackoffMs.size() - 1u)];
                    if (backoffIndex + 1u < kReconnectBackoffMs.size())
                    {
                        ++backoffIndex;
                    }
                    WaitForSingleObject(hWakeEvent, delayMs);
                }
            }

            CloseHandle(hReadEvent);
            CloseHandle(hWriteEvent);
        }
    };

    InputServiceClient::InputServiceClient() : m_impl(std::make_unique<Impl>()) {}
    InputServiceClient::~InputServiceClient() = default;

    void InputServiceClient::Start(InputServiceClientCallbacks callbacks)
    {
        if (m_impl)
        {
            m_impl->Start(std::move(callbacks));
        }
    }

    void InputServiceClient::Stop()
    {
        if (m_impl)
        {
            m_impl->Stop();
        }
    }

    void InputServiceClient::RefreshConnection()
    {
        if (m_impl)
        {
            m_impl->RefreshConnection();
        }
    }

    bool InputServiceClient::IsConnected() const noexcept
    {
        return m_impl && m_impl->connected.load(std::memory_order_acquire);
    }

    uint32_t InputServiceClient::CapabilityFlags() const noexcept
    {
        return m_impl ? m_impl->capabilityFlags.load(std::memory_order_acquire) : 0u;
    }

    SoftKvm::InputServiceStatus InputServiceClient::GetStatus() const
    {
        if (!m_impl)
        {
            return QueryInputServiceStatus();
        }
        if (!m_impl->running.load(std::memory_order_acquire))
        {
            return QueryInputServiceStatus();
        }
        std::lock_guard<std::mutex> lk(m_impl->statusMutex);
        return m_impl->cachedStatus;
    }

    void InputServiceClient::SetUipiBlockedHint(bool blocked)
    {
        if (m_impl)
        {
            m_impl->SetUipiBlockedHint(blocked);
        }
    }

    bool InputServiceClient::SubmitInjectBatch(
        InjectBatchPayload const& batch,
        InjectAckPayload& outAck,
        uint32_t timeoutMs,
        bool trace)
    {
        if (!m_impl)
        {
            outAck = {};
            return false;
        }
        return m_impl->SubmitInjectBatch(batch, outAck, timeoutMs, trace);
    }

    bool InputServiceClient::TrySubmitRelativeAsync(
        InjectBatchPayload const& batch, MoveAckWindow::Completion completion, bool trace)
    {
        return m_impl && (CapabilityFlags() & kCapInjectTiming) && IsRelativeMotionOnly(batch)
            && m_impl->EnqueueInjection(batch, trace, &completion) != 0;
    }

    bool InputServiceClient::WaitForPendingMoves(uint32_t timeoutMs)
    {
        return !m_impl || m_impl->WaitForPendingMoves(timeoutMs);
    }

    bool InputServiceClient::SendCapturePolicy(UpdateCapturePolicyPayload const& policy, uint16_t policyFlags)
    {
        if (!m_impl)
        {
            return false;
        }
        return m_impl->SendCapturePolicy(policy, policyFlags);
    }

    bool InputServiceClient::SendEmergencyUnlock(uint32_t sessionId)
    {
        if (!m_impl)
        {
            return false;
        }
        return m_impl->SendEmergencyUnlock(sessionId);
    }

    bool InputServiceClient::SendKeyUpSweep(uint32_t sessionId)
    {
        if (!m_impl)
        {
            return false;
        }
        return m_impl->SendKeyUpSweep(sessionId);
    }

    bool InputServiceClient::IsServiceInstalled()
    {
        return QueryScmState().installed;
    }

    bool InputServiceClient::IsServiceRunning()
    {
        return QueryScmState().running;
    }

    SoftKvm::InputServiceStatus InputServiceClient::QueryInputServiceStatus()
    {
        ScmStateSnapshot const scm = QueryScmState();
        RegistryServiceMetadata const reg = ReadRegistryServiceMetadata();
        std::string const bundledSha = GetBundledServiceSha256Cached();

        SoftKvm::InputServiceStatus status{};
        status.installed = scm.installed;
        status.running = scm.running;
        status.connected = false;
        status.uiAccessActive = false;
        status.desktopKind = 0;
        status.desktopAttached = false;
        status.uipiBlockedHint = false;

        uint32_t const effectiveProtoVer = reg.hasProtocolVersion ? reg.protocolVersion : kProtocolVersion;
        status.updateState = static_cast<uint8_t>(ServiceVersionPolicy::EvaluateServiceVersion(
            status.installed,
            effectiveProtoVer,
            kProtocolVersion,
            reg.installedSha256,
            bundledSha));
        if (status.installed && !reg.trustedClientExe.empty())
        {
            std::string normTrusted;
            if (!NormalizeTrustedClientPath(reg.trustedClientExe, normTrusted))
            {
                status.updateState = static_cast<uint8_t>(ServiceUpdateState::IncompatibleUpdateRequired);
            }
        }
        return status;
    }

    bool InputServiceClient::InstallOrUpdateInputService(std::wstring* outError)
    {
        if (outError) outError->clear();

        std::wstring const serviceExe = GetBundledServiceExePath();
        if (!Util::FileExists(serviceExe))
        {
            if (outError)
            {
                *outError = L"未找到随包服务程序 MiDisplayInputService.exe";
            }
            return false;
        }

        std::wstring const selfExe = GetCurrentProcessExePath();
        if (selfExe.empty())
        {
            if (outError)
            {
                *outError = L"无法定位当前 midisplayd.exe 路径";
            }
            return false;
        }

        std::string normalizedSelf;
        if (!NormalizeTrustedClientPath(Util::WideToUtf8(selfExe), normalizedSelf))
        {
            if (outError)
            {
                *outError = L"当前程序路径不符合受信任本地 midisplayd.exe 安全校验";
            }
            return false;
        }

        std::wstring const params = L"--install-service --client-exe \"" + selfExe + L"\"";
        return RunElevatedServiceCommand(serviceExe, params, outError);
    }

    bool InputServiceClient::UninstallInputService(std::wstring* outError)
    {
        if (outError) outError->clear();

        // 优先使用随包 MiDisplayInputService.exe 执行卸载，确保停止服务后 0ms 直接删净 Program Files 目录
        std::wstring serviceExe = GetBundledServiceExePath();
        if (!Util::FileExists(serviceExe))
        {
            serviceExe = GetInstalledProgramFilesServiceExePath();
        }
        if (!Util::FileExists(serviceExe))
        {
            if (!IsServiceInstalled())
            {
                return true;
            }
            if (outError)
            {
                *outError = L"未找到系统输入服务卸载程序 MiDisplayInputService.exe";
            }
            return false;
        }

        return RunElevatedServiceCommand(serviceExe, L"--uninstall-service", outError);
    }

    bool InputServiceClient::IsFirewallRulesAllowed()
    {
        return MiDisplay::Firewall::AreMiDisplayFirewallRulesAllowed();
    }

    bool InputServiceClient::AllowFirewallRules(std::wstring* outError)
    {
        if (outError) outError->clear();

        std::wstring const serviceExe = GetBundledServiceExePath();
        if (!Util::FileExists(serviceExe))
        {
            if (outError)
            {
                *outError = L"未找到随包服务程序 MiDisplayInputService.exe";
            }
            return false;
        }

        return RunElevatedServiceCommand(serviceExe, L"--allow-firewall", outError);
    }

    bool InputServiceClient::InstallInputServiceAndAllowFirewall(std::wstring* outError, bool* outCancelled)
    {
        if (outError) outError->clear();
        if (outCancelled) *outCancelled = false;

        std::wstring const serviceExe = GetBundledServiceExePath();
        if (!Util::FileExists(serviceExe))
        {
            if (outError)
            {
                *outError = L"未找到随包服务程序 MiDisplayInputService.exe";
            }
            return false;
        }

        std::wstring const selfExe = GetCurrentProcessExePath();
        if (selfExe.empty())
        {
            if (outError)
            {
                *outError = L"无法定位当前 midisplayd.exe 路径";
            }
            return false;
        }

        std::string normalizedSelf;
        if (!NormalizeTrustedClientPath(Util::WideToUtf8(selfExe), normalizedSelf))
        {
            if (outError)
            {
                *outError = L"当前程序路径不符合受信任本地 midisplayd.exe 安全校验";
            }
            return false;
        }

        std::wstring const params = L"--install-service --allow-firewall --client-exe \"" + selfExe + L"\"";
        return RunElevatedServiceCommand(serviceExe, params, outError, outCancelled);
    }
} // namespace MiDisplay::InputService

#else

namespace MiDisplay::InputService
{
    struct InputServiceClient::Impl {};

    InputServiceClient::InputServiceClient() : m_impl(std::make_unique<Impl>()) {}
    InputServiceClient::~InputServiceClient() = default;
    void InputServiceClient::Start(InputServiceClientCallbacks) {}
    void InputServiceClient::Stop() {}
    void InputServiceClient::RefreshConnection() {}
    bool InputServiceClient::IsConnected() const noexcept { return false; }
    uint32_t InputServiceClient::CapabilityFlags() const noexcept { return 0u; }
    SoftKvm::InputServiceStatus InputServiceClient::GetStatus() const { return {}; }
    void InputServiceClient::SetUipiBlockedHint(bool) {}
    bool InputServiceClient::SubmitInjectBatch(InjectBatchPayload const&, InjectAckPayload& ack, uint32_t, bool) { ack = {}; return false; }
    bool InputServiceClient::TrySubmitRelativeAsync(InjectBatchPayload const&, MoveAckWindow::Completion, bool) { return false; }
    bool InputServiceClient::WaitForPendingMoves(uint32_t) { return true; }
    bool InputServiceClient::SendCapturePolicy(UpdateCapturePolicyPayload const&, uint16_t) { return false; }
    bool InputServiceClient::SendEmergencyUnlock(uint32_t) { return false; }
    bool InputServiceClient::SendKeyUpSweep(uint32_t) { return false; }
    bool InputServiceClient::IsServiceInstalled() { return false; }
    bool InputServiceClient::IsServiceRunning() { return false; }
    SoftKvm::InputServiceStatus InputServiceClient::QueryInputServiceStatus() { return {}; }
    bool InputServiceClient::InstallOrUpdateInputService(std::wstring*) { return false; }
    bool InputServiceClient::UninstallInputService(std::wstring*) { return false; }
    bool InputServiceClient::IsFirewallRulesAllowed() { return false; }
    bool InputServiceClient::AllowFirewallRules(std::wstring*) { return false; }
    bool InputServiceClient::InstallInputServiceAndAllowFirewall(std::wstring*, bool* outCancelled)
    {
        if (outCancelled) *outCancelled = false;
        return false;
    }
} // namespace MiDisplay::InputService

#endif
