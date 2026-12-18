#include "InputHelperRuntime.h"
#include "InputServiceProtocol.h"

#include <aclapi.h>
#include <knownfolders.h>
#include <objbase.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wtsapi32.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cwchar>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace
{
    using namespace MiDisplay::InputService;

    constexpr wchar_t kInstallDirName[] = L"MiDisplayService";
    constexpr wchar_t kInstalledExeName[] = L"MiDisplayInputService.exe";
    constexpr wchar_t kProtectedDirSddl[] = L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FRFX;;;BU)";
    constexpr wchar_t kProtectedFileSddl[] = L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FRFX;;;BU)";
    constexpr wchar_t kProtectedEventSddl[] = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)";
    constexpr wchar_t kServiceDescription[] =
        L"Provides elevated UIAccess and secure-desktop input injection and hook relay for MiDisplay Soft KVM.";

    constexpr DWORD kServiceStopWaitMs = 10000u;
    constexpr DWORD kServiceStartWaitMs = 10000u;
    constexpr DWORD kHelperGracefulStopMs = 2000u;
    constexpr DWORD kHelperHealthyRunMs = 15000u;

    SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
    SERVICE_STATUS g_serviceStatus{};
    HANDLE g_serviceStopEvent = nullptr;
    HANDLE g_sessionWakeEvent = nullptr;

    std::wstring GetSelfExecutablePath()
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

    std::wstring GetDirectoryPart(std::wstring const& fullPath)
    {
        size_t const pos = fullPath.find_last_of(L"\\/");
        if (pos == std::wstring::npos)
        {
            return {};
        }
        return fullPath.substr(0, pos);
    }

    bool EqualsIgnoreCaseWide(std::wstring_view a, std::wstring_view b) noexcept
    {
        if (a.size() != b.size())
        {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i)
        {
            wchar_t const ca = (a[i] >= L'A' && a[i] <= L'Z') ? static_cast<wchar_t>(a[i] - L'A' + L'a') : a[i];
            wchar_t const cb = (b[i] >= L'A' && b[i] <= L'Z') ? static_cast<wchar_t>(b[i] - L'A' + L'a') : b[i];
            if (ca != cb)
            {
                return false;
            }
        }
        return true;
    }

    bool ParseUnsignedInt32(wchar_t const* text, uint32_t& outValue) noexcept
    {
        if (text == nullptr || *text == L'\0')
        {
            return false;
        }
        wchar_t* endPtr = nullptr;
        unsigned long long const val = std::wcstoull(text, &endPtr, 10);
        if (endPtr == text || *endPtr != L'\0' || val > 0xFFFFFFFFULL)
        {
            return false;
        }
        outValue = static_cast<uint32_t>(val);
        return true;
    }

    bool GetInstallPaths(std::wstring& outDir, std::wstring& outExePath)
    {
        outDir.clear();
        outExePath.clear();
        PWSTR pfPath = nullptr;
        HRESULT const hr = SHGetKnownFolderPath(FOLDERID_ProgramFiles, KF_FLAG_DEFAULT, nullptr, &pfPath);
        if (FAILED(hr) || pfPath == nullptr || pfPath[0] == L'\0')
        {
            if (pfPath != nullptr)
            {
                CoTaskMemFree(pfPath);
            }
            return false;
        }
        std::wstring base(pfPath);
        CoTaskMemFree(pfPath);
        while (!base.empty() && (base.back() == L'\\' || base.back() == L'/'))
        {
            base.pop_back();
        }
        outDir = base + L"\\" + kInstallDirName;
        outExePath = outDir + L"\\" + kInstalledExeName;
        return true;
    }

    bool ApplyProtectedSddlToPath(std::wstring const& path, wchar_t const* sddl)
    {
        PSECURITY_DESCRIPTOR pSd = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                sddl,
                SDDL_REVISION_1,
                &pSd,
                nullptr) == FALSE
            || pSd == nullptr)
        {
            return false;
        }

        BOOL daclPresent = FALSE;
        BOOL daclDefaulted = FALSE;
        PACL pDacl = nullptr;
        bool ok = false;
        if (GetSecurityDescriptorDacl(pSd, &daclPresent, &pDacl, &daclDefaulted) != FALSE
            && daclPresent != FALSE
            && pDacl != nullptr)
        {
            std::wstring mutablePath = path;
            DWORD const secErr = SetNamedSecurityInfoW(
                mutablePath.data(),
                SE_FILE_OBJECT,
                DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                nullptr,
                nullptr,
                pDacl,
                nullptr);
            ok = (secErr == ERROR_SUCCESS);
        }

        LocalFree(pSd);
        return ok;
    }

    void DeleteLegacyScheduledTaskSilent()
    {
        wchar_t sysDir[MAX_PATH]{};
        UINT const n = GetSystemDirectoryW(sysDir, static_cast<UINT>(std::size(sysDir)));
        std::wstring schtasksExe = (n > 0u && n < std::size(sysDir))
            ? (std::wstring(sysDir, n) + L"\\schtasks.exe")
            : L"schtasks.exe";

        std::wstring cmdLine = L"\"" + schtasksExe + L"\" /Delete /TN \"MiDisplayElevated\" /F";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(
                schtasksExe.c_str(),
                cmdLine.data(),
                nullptr,
                nullptr,
                FALSE,
                CREATE_NO_WINDOW,
                nullptr,
                nullptr,
                &si,
                &pi) != FALSE)
        {
            WaitForSingleObject(pi.hProcess, 5000u);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }

    bool EnableTokenPrivilege(HANDLE hToken, wchar_t const* privilegeName) noexcept
    {
        LUID luid{};
        if (LookupPrivilegeValueW(nullptr, privilegeName, &luid) == FALSE)
        {
            return false;
        }
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1u;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), nullptr, nullptr);
        return GetLastError() == ERROR_SUCCESS;
    }

    bool StopServiceAndWait(SC_HANDLE hSvc, DWORD timeoutMs) noexcept
    {
        SERVICE_STATUS_PROCESS ssp{};
        DWORD bytesNeeded = 0;
        if (QueryServiceStatusEx(
                hSvc,
                SC_STATUS_PROCESS_INFO,
                reinterpret_cast<LPBYTE>(&ssp),
                sizeof(ssp),
                &bytesNeeded) == FALSE)
        {
            return false;
        }
        if (ssp.dwCurrentState == SERVICE_STOPPED)
        {
            return true;
        }

        SERVICE_STATUS stopStatus{};
        ControlService(hSvc, SERVICE_CONTROL_STOP, &stopStatus);

        ULONGLONG const deadline = GetTickCount64() + timeoutMs;
        while (GetTickCount64() < deadline)
        {
            Sleep(150u);
            if (QueryServiceStatusEx(
                    hSvc,
                    SC_STATUS_PROCESS_INFO,
                    reinterpret_cast<LPBYTE>(&ssp),
                    sizeof(ssp),
                    &bytesNeeded) == FALSE)
            {
                return false;
            }
            if (ssp.dwCurrentState == SERVICE_STOPPED)
            {
                return true;
            }
        }
        return false;
    }

    bool StartServiceAndWaitRunning(SC_HANDLE hSvc, DWORD timeoutMs) noexcept
    {
        if (StartServiceW(hSvc, 0, nullptr) == FALSE)
        {
            DWORD const err = GetLastError();
            if (err != ERROR_SERVICE_ALREADY_RUNNING)
            {
                return false;
            }
        }

        ULONGLONG const deadline = GetTickCount64() + timeoutMs;
        while (GetTickCount64() < deadline)
        {
            SERVICE_STATUS_PROCESS ssp{};
            DWORD bytesNeeded = 0;
            if (QueryServiceStatusEx(
                    hSvc,
                    SC_STATUS_PROCESS_INFO,
                    reinterpret_cast<LPBYTE>(&ssp),
                    sizeof(ssp),
                    &bytesNeeded) == FALSE)
            {
                return false;
            }
            if (ssp.dwCurrentState == SERVICE_RUNNING)
            {
                return true;
            }
            if (ssp.dwCurrentState == SERVICE_STOPPED)
            {
                return false;
            }
            Sleep(150u);
        }
        return false;
    }

    bool WriteRegistryString(HKEY hKey, wchar_t const* valueName, std::wstring const& value) noexcept
    {
        DWORD const cbData = static_cast<DWORD>((value.size() + 1u) * sizeof(wchar_t));
        return RegSetValueExW(
            hKey,
            valueName,
            0,
            REG_SZ,
            reinterpret_cast<BYTE const*>(value.c_str()),
            cbData) == ERROR_SUCCESS;
    }

    bool WriteRegistryDword(HKEY hKey, wchar_t const* valueName, DWORD value) noexcept
    {
        return RegSetValueExW(
            hKey,
            valueName,
            0,
            REG_DWORD,
            reinterpret_cast<BYTE const*>(&value),
            sizeof(value)) == ERROR_SUCCESS;
    }

    // =========================================================================
    // 模式 2：--install-service --client-exe <path>
    // =========================================================================

    int RunInstallService(std::wstring const& clientExeArgW)
    {
        // 1. 严格规范化并校验客户端路径（拒绝 UNC / .. / 末尾点空格 / 非 MiDisplay.exe）
        std::string const clientUtf8 = WideToUtf8(clientExeArgW);
        std::string normalizedClientUtf8;
        if (!NormalizeTrustedClientPath(clientUtf8, normalizedClientUtf8))
        {
            return 2;
        }
        std::wstring const normalizedClientW = Utf8ToWide(normalizedClientUtf8);

        // 2. 获取 %ProgramFiles%\MiDisplayService（绝不使用 %LOCALAPPDATA%）
        std::wstring installDir;
        std::wstring installedExe;
        if (!GetInstallPaths(installDir, installedExe))
        {
            return 3;
        }

        // 3. 创建目录并立即强制应用受保护 SDDL（禁用继承，普通用户仅只读执行）
        if (CreateDirectoryW(installDir.c_str(), nullptr) == FALSE)
        {
            DWORD const err = GetLastError();
            if (err != ERROR_ALREADY_EXISTS)
            {
                return 4;
            }
        }
        DWORD const dirAttrs = GetFileAttributesW(installDir.c_str());
        if (dirAttrs == INVALID_FILE_ATTRIBUTES
            || (dirAttrs & FILE_ATTRIBUTE_DIRECTORY) == 0u
            || (dirAttrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u)
        {
            // 防符号链接 / Junction 劫持
            return 5;
        }
        if (!ApplyProtectedSddlToPath(installDir, kProtectedDirSddl))
        {
            return 6;
        }

        // 4. 打开 SCM；如旧服务存在则先优雅停止并等待退出
        SC_HANDLE hScm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
        if (hScm == nullptr)
        {
            return 7;
        }

        SC_HANDLE hExisting = OpenServiceW(
            hScm,
            kServiceName,
            SERVICE_ALL_ACCESS);
        if (hExisting != nullptr)
        {
            StopServiceAndWait(hExisting, kServiceStopWaitMs);
        }

        // 5. 原子复制当前可执行文件至 %ProgramFiles%\MiDisplayService\MiDisplayInputService.exe
        std::wstring const selfExe = GetSelfExecutablePath();
        if (selfExe.empty())
        {
            if (hExisting != nullptr) CloseServiceHandle(hExisting);
            CloseServiceHandle(hScm);
            return 8;
        }

        if (!EqualsIgnoreCaseWide(selfExe, installedExe))
        {
            std::wstring const tmpExe = installedExe + L".tmp";
            DeleteFileW(tmpExe.c_str());
            if (CopyFileW(selfExe.c_str(), tmpExe.c_str(), FALSE) == FALSE)
            {
                if (hExisting != nullptr) CloseServiceHandle(hExisting);
                CloseServiceHandle(hScm);
                return 9;
            }
            if (!ApplyProtectedSddlToPath(tmpExe, kProtectedFileSddl))
            {
                DeleteFileW(tmpExe.c_str());
                if (hExisting != nullptr) CloseServiceHandle(hExisting);
                CloseServiceHandle(hScm);
                return 10;
            }

            bool moved = false;
            for (int attempt = 0; attempt < 20; ++attempt)
            {
                if (MoveFileExW(
                        tmpExe.c_str(),
                        installedExe.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE)
                {
                    moved = true;
                    break;
                }
                Sleep(150u);
            }
            if (!moved)
            {
                DeleteFileW(tmpExe.c_str());
                if (hExisting != nullptr) CloseServiceHandle(hExisting);
                CloseServiceHandle(hScm);
                return 11;
            }
        }

        if (!ApplyProtectedSddlToPath(installedExe, kProtectedFileSddl))
        {
            if (hExisting != nullptr) CloseServiceHandle(hExisting);
            CloseServiceHandle(hScm);
            return 12;
        }

        // 6. 使用 BCrypt 计算已安装二进制的 64 字符小写十六进制 SHA-256
        std::string sha256Hex;
        if (!ComputeFileSha256Hex(installedExe, sha256Hex) || sha256Hex.size() != kSha256HexBytes)
        {
            if (hExisting != nullptr) CloseServiceHandle(hExisting);
            CloseServiceHandle(hScm);
            return 13;
        }

        // 7. 写入 HKLM\SOFTWARE\MiDisplay\InputService 注册表配置
        HKEY hKey = nullptr;
        if (RegCreateKeyExW(
                HKEY_LOCAL_MACHINE,
                kRegistrySubKey,
                0,
                nullptr,
                REG_OPTION_NON_VOLATILE,
                KEY_SET_VALUE | KEY_QUERY_VALUE,
                nullptr,
                &hKey,
                nullptr) != ERROR_SUCCESS
            || hKey == nullptr)
        {
            if (hExisting != nullptr) CloseServiceHandle(hExisting);
            CloseServiceHandle(hScm);
            return 14;
        }

        bool const regOk = WriteRegistryString(hKey, kRegValTrustedClientExe, normalizedClientW)
            && WriteRegistryString(hKey, kRegValInstalledExePath, installedExe)
            && WriteRegistryString(hKey, kRegValInstalledSha256, Utf8ToWide(sha256Hex))
            && WriteRegistryDword(hKey, kRegValProtocolVersion, static_cast<DWORD>(kProtocolVersion));
        RegCloseKey(hKey);
        if (!regOk)
        {
            if (hExisting != nullptr) CloseServiceHandle(hExisting);
            CloseServiceHandle(hScm);
            return 15;
        }

        // 8. 创建或更新 SCM 服务（binPath 强制带双引号防 Unquoted Service Path）
        std::wstring const quotedBinPath = L"\"" + installedExe + L"\" --service";
        SC_HANDLE hSvc = hExisting;
        if (hSvc == nullptr)
        {
            hSvc = CreateServiceW(
                hScm,
                kServiceName,
                kServiceDisplayName,
                SERVICE_ALL_ACCESS,
                SERVICE_WIN32_OWN_PROCESS,
                SERVICE_AUTO_START,
                SERVICE_ERROR_NORMAL,
                quotedBinPath.c_str(),
                nullptr,
                nullptr,
                nullptr,
                nullptr, // LocalSystem
                nullptr);
            if (hSvc == nullptr)
            {
                CloseServiceHandle(hScm);
                return 16;
            }
        }
        else
        {
            if (ChangeServiceConfigW(
                    hSvc,
                    SERVICE_WIN32_OWN_PROCESS,
                    SERVICE_AUTO_START,
                    SERVICE_ERROR_NORMAL,
                    quotedBinPath.c_str(),
                    nullptr,
                    nullptr,
                    nullptr,
                    L"LocalSystem",
                    L"",
                    kServiceDisplayName) == FALSE)
            {
                CloseServiceHandle(hSvc);
                CloseServiceHandle(hScm);
                return 17;
            }
        }

        // 9. 配置自动恢复策略（1s / 3s / 5s 重启，1 小时重置计数）与服务描述
        SC_ACTION actions[3]{};
        actions[0].Type = SC_ACTION_RESTART;
        actions[0].Delay = 1000u;
        actions[1].Type = SC_ACTION_RESTART;
        actions[1].Delay = 3000u;
        actions[2].Type = SC_ACTION_RESTART;
        actions[2].Delay = 5000u;

        SERVICE_FAILURE_ACTIONSW fa{};
        fa.dwResetPeriod = 3600u;
        fa.lpRebootMsg = nullptr;
        fa.lpCommand = nullptr;
        fa.cActions = 3u;
        fa.lpsaActions = actions;
        ChangeServiceConfig2W(hSvc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);

        SERVICE_FAILURE_ACTIONS_FLAG faFlag{};
        faFlag.fFailureActionsOnNonCrashFailures = TRUE;
        ChangeServiceConfig2W(hSvc, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &faFlag);

        std::wstring descBuf(kServiceDescription);
        SERVICE_DESCRIPTIONW svcDesc{};
        svcDesc.lpDescription = descBuf.data();
        ChangeServiceConfig2W(hSvc, SERVICE_CONFIG_DESCRIPTION, &svcDesc);

        // 10. 启动服务并等待 SERVICE_RUNNING（最多 10 秒）
        bool const started = StartServiceAndWaitRunning(hSvc, kServiceStartWaitMs);
        CloseServiceHandle(hSvc);
        CloseServiceHandle(hScm);

        // 11. 顺手静默清理遗留 MiDisplayElevated 计划任务
        DeleteLegacyScheduledTaskSilent();

        return started ? 0 : 18;
    }

    // =========================================================================
    // 模式 3：--uninstall-service
    // =========================================================================

    int RunUninstallService()
    {
        // 1. 停止并删除 SCM 服务
        SC_HANDLE hScm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
        if (hScm != nullptr)
        {
            SC_HANDLE hSvc = OpenServiceW(hScm, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
            if (hSvc != nullptr)
            {
                StopServiceAndWait(hSvc, kServiceStopWaitMs);
                DeleteService(hSvc);
                CloseServiceHandle(hSvc);
            }
            CloseServiceHandle(hScm);
        }

        // 2. 删除注册表项 HKLM\SOFTWARE\MiDisplay\InputService
        RegDeleteTreeW(HKEY_LOCAL_MACHINE, kRegistrySubKey);

        // 3. 删除安装文件与目录（若正从安装目录自身执行，标记重启删除兜底）
        std::wstring installDir;
        std::wstring installedExe;
        if (GetInstallPaths(installDir, installedExe))
        {
            std::wstring const tmpExe = installedExe + L".tmp";
            DeleteFileW(tmpExe.c_str());

            bool exeDeleted = false;
            if (GetFileAttributesW(installedExe.c_str()) == INVALID_FILE_ATTRIBUTES)
            {
                exeDeleted = true;
            }
            else if (EqualsIgnoreCaseWide(GetSelfExecutablePath(), installedExe))
            {
                // 若卸载进程自身正是 Program Files 内的已安装副本，Windows 不允许运行中自删，直接交由重启清理避免 2.25s 空等
                exeDeleted = false;
            }
            else
            {
                for (int attempt = 0; attempt < 15; ++attempt)
                {
                    if (DeleteFileW(installedExe.c_str()) != FALSE
                        || GetLastError() == ERROR_FILE_NOT_FOUND)
                    {
                        exeDeleted = true;
                        break;
                    }
                    Sleep(150u);
                }
            }

            if (!exeDeleted)
            {
                MoveFileExW(installedExe.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
                MoveFileExW(installDir.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
            }
            else if (GetFileAttributesW(installDir.c_str()) != INVALID_FILE_ATTRIBUTES)
            {
                if (RemoveDirectoryW(installDir.c_str()) == FALSE)
                {
                    DWORD const err = GetLastError();
                    if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND)
                    {
                        MoveFileExW(installDir.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
                    }
                }
            }
        }

        // 4. 顺手静默清理遗留 MiDisplayElevated 计划任务
        DeleteLegacyScheduledTaskSilent();
        return 0;
    }

    // =========================================================================
    // 模式 1：--service（Session 0 LocalSystem SCM 服务监督器）
    // =========================================================================

    void ReportServiceStatus(DWORD currentState, DWORD win32ExitCode, DWORD waitHintMs) noexcept
    {
        if (g_statusHandle == nullptr)
        {
            return;
        }
        static DWORD s_checkPoint = 1u;
        g_serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
        g_serviceStatus.dwCurrentState = currentState;
        g_serviceStatus.dwWin32ExitCode = win32ExitCode;
        g_serviceStatus.dwServiceSpecificExitCode = 0u;
        g_serviceStatus.dwWaitHint = waitHintMs;

        if (currentState == SERVICE_RUNNING)
        {
            g_serviceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP
                | SERVICE_ACCEPT_SHUTDOWN
                | SERVICE_ACCEPT_PRESHUTDOWN
                | SERVICE_ACCEPT_SESSIONCHANGE
                | SERVICE_ACCEPT_POWEREVENT;
            g_serviceStatus.dwCheckPoint = 0u;
        }
        else if (currentState == SERVICE_STOPPED)
        {
            g_serviceStatus.dwControlsAccepted = 0u;
            g_serviceStatus.dwCheckPoint = 0u;
        }
        else
        {
            g_serviceStatus.dwControlsAccepted = 0u;
            g_serviceStatus.dwCheckPoint = s_checkPoint++;
        }

        SetServiceStatus(g_statusHandle, &g_serviceStatus);
    }

    DWORD WINAPI ServiceCtrlHandlerEx(
        DWORD dwControl,
        DWORD dwEventType,
        LPVOID lpEventData,
        LPVOID lpContext)
    {
        (void)lpEventData;
        (void)lpContext;

        switch (dwControl)
        {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
        case SERVICE_CONTROL_PRESHUTDOWN:
            ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 5000u);
            if (g_serviceStopEvent != nullptr)
            {
                SetEvent(g_serviceStopEvent);
            }
            return NO_ERROR;

        case SERVICE_CONTROL_SESSIONCHANGE:
            switch (dwEventType)
            {
            case WTS_CONSOLE_CONNECT:
            case WTS_CONSOLE_DISCONNECT:
            case WTS_SESSION_LOGON:
            case WTS_SESSION_LOGOFF:
            case WTS_SESSION_LOCK:
            case WTS_SESSION_UNLOCK:
                if (g_sessionWakeEvent != nullptr)
                {
                    SetEvent(g_sessionWakeEvent);
                }
                break;
            default:
                break;
            }
            return NO_ERROR;

        case SERVICE_CONTROL_POWEREVENT:
            if (dwEventType == PBT_APMRESUMEAUTOMATIC || dwEventType == PBT_APMRESUMESUSPEND)
            {
                if (g_sessionWakeEvent != nullptr)
                {
                    SetEvent(g_sessionWakeEvent);
                }
            }
            return NO_ERROR;

        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;

        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
        }
    }

    HANDLE CreateProtectedHelperStopEvent(uint32_t sessionId)
    {
        std::wstring const eventName = BuildHelperStopEventName(sessionId);
        PSECURITY_DESCRIPTOR pSd = nullptr;
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = FALSE;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                kProtectedEventSddl,
                SDDL_REVISION_1,
                &pSd,
                nullptr) != FALSE)
        {
            sa.lpSecurityDescriptor = pSd;
        }
        HANDLE hEvent = CreateEventW(pSd != nullptr ? &sa : nullptr, TRUE, FALSE, eventName.c_str());
        if (pSd != nullptr)
        {
            LocalFree(pSd);
        }
        if (hEvent != nullptr)
        {
            ResetEvent(hEvent);
        }
        return hEvent;
    }

    struct ActiveHelperProcess
    {
        HANDLE hProcess{ nullptr };
        HANDLE hStopEvent{ nullptr };
        DWORD sessionId{ 0xFFFFFFFFu };
        ULONGLONG startedAtMs{ 0u };
    };

    void StopHelperGracefully(ActiveHelperProcess& helper) noexcept
    {
        if (helper.hStopEvent != nullptr)
        {
            SetEvent(helper.hStopEvent);
        }
        if (helper.hProcess != nullptr)
        {
            DWORD const wr = WaitForSingleObject(helper.hProcess, kHelperGracefulStopMs);
            if (wr == WAIT_TIMEOUT)
            {
                TerminateProcess(helper.hProcess, 1u);
                WaitForSingleObject(helper.hProcess, 1000u);
            }
            CloseHandle(helper.hProcess);
            helper.hProcess = nullptr;
        }
        if (helper.hStopEvent != nullptr)
        {
            CloseHandle(helper.hStopEvent);
            helper.hStopEvent = nullptr;
        }
        helper.sessionId = 0xFFFFFFFFu;
        helper.startedAtMs = 0u;
    }

    bool SpawnHelperForSession(
        DWORD sessionId,
        std::wstring const& selfExePath,
        std::wstring const& workDir,
        ActiveHelperProcess& outHelper)
    {
        outHelper = {};

        HANDLE hSelfToken = nullptr;
        if (OpenProcessToken(
                GetCurrentProcess(),
                TOKEN_DUPLICATE
                    | TOKEN_QUERY
                    | TOKEN_ASSIGN_PRIMARY
                    | TOKEN_ADJUST_DEFAULT
                    | TOKEN_ADJUST_SESSIONID
                    | TOKEN_ADJUST_PRIVILEGES,
                &hSelfToken) == FALSE
            || hSelfToken == nullptr)
        {
            return false;
        }

        // 确保 TCB 与主令牌分配权限处于启用状态
        EnableTokenPrivilege(hSelfToken, SE_TCB_NAME);
        EnableTokenPrivilege(hSelfToken, SE_ASSIGNPRIMARYTOKEN_NAME);
        EnableTokenPrivilege(hSelfToken, SE_INCREASE_QUOTA_NAME);

        HANDLE hHelperToken = nullptr;
        BOOL const dupOk = DuplicateTokenEx(
            hSelfToken,
            MAXIMUM_ALLOWED,
            nullptr,
            SecurityImpersonation,
            TokenPrimary,
            &hHelperToken);
        CloseHandle(hSelfToken);
        if (dupOk == FALSE || hHelperToken == nullptr)
        {
            return false;
        }

        if (SetTokenInformation(hHelperToken, TokenSessionId, &sessionId, sizeof(sessionId)) == FALSE)
        {
            CloseHandle(hHelperToken);
            return false;
        }

        // 注入 TokenUIAccess = 1（LocalSystem 具备 SE_TCB_NAME 可直接开启，不依赖 EV 证书）
        DWORD uiAccess = 1u;
        SetTokenInformation(hHelperToken, TokenUIAccess, &uiAccess, sizeof(uiAccess));

        HANDLE hStopEvent = CreateProtectedHelperStopEvent(sessionId);

        std::wstring cmdLine = L"\"" + selfExePath + L"\" --helper --session "
            + std::to_wstring(sessionId)
            + L" --parent-pid "
            + std::to_wstring(GetCurrentProcessId());

        wchar_t desktopBuf[] = L"winsta0\\default";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.lpDesktop = desktopBuf;

        PROCESS_INFORMATION pi{};
        BOOL const created = CreateProcessAsUserW(
            hHelperToken,
            selfExePath.c_str(),
            cmdLine.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW | HIGH_PRIORITY_CLASS,
            nullptr,
            workDir.empty() ? nullptr : workDir.c_str(),
            &si,
            &pi);
        CloseHandle(hHelperToken);

        if (created == FALSE)
        {
            if (hStopEvent != nullptr)
            {
                CloseHandle(hStopEvent);
            }
            return false;
        }

        CloseHandle(pi.hThread);
        outHelper.hProcess = pi.hProcess;
        outHelper.hStopEvent = hStopEvent;
        outHelper.sessionId = sessionId;
        outHelper.startedAtMs = GetTickCount64();
        return true;
    }

    VOID WINAPI ServiceMainProc(DWORD argc, LPWSTR* argv)
    {
        (void)argc;
        (void)argv;

        g_statusHandle = RegisterServiceCtrlHandlerExW(kServiceName, ServiceCtrlHandlerEx, nullptr);
        if (g_statusHandle == nullptr)
        {
            return;
        }

        ReportServiceStatus(SERVICE_START_PENDING, NO_ERROR, 3000u);

        g_serviceStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_sessionWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (g_serviceStopEvent == nullptr || g_sessionWakeEvent == nullptr)
        {
            if (g_serviceStopEvent != nullptr) CloseHandle(g_serviceStopEvent);
            if (g_sessionWakeEvent != nullptr) CloseHandle(g_sessionWakeEvent);
            g_serviceStopEvent = nullptr;
            g_sessionWakeEvent = nullptr;
            ReportServiceStatus(SERVICE_STOPPED, ERROR_OUTOFMEMORY, 0u);
            return;
        }

        std::wstring const selfExePath = GetSelfExecutablePath();
        std::wstring const workDir = GetDirectoryPart(selfExePath);

        ReportServiceStatus(SERVICE_RUNNING, NO_ERROR, 0u);

        ActiveHelperProcess helper{};
        constexpr std::array<DWORD, 4> kBackoffScheduleMs = { 500u, 1000u, 2000u, 5000u };
        size_t backoffIndex = 0u;

        while (WaitForSingleObject(g_serviceStopEvent, 0u) != WAIT_OBJECT_0)
        {
            DWORD const activeSession = WTSGetActiveConsoleSessionId();

            // 尚无活跃控制台会话：停掉旧助手并等待会话到来
            if (activeSession == 0xFFFFFFFFu)
            {
                if (helper.hProcess != nullptr)
                {
                    StopHelperGracefully(helper);
                }
                backoffIndex = 0u;
                HANDLE waits[2] = { g_serviceStopEvent, g_sessionWakeEvent };
                WaitForMultipleObjects(2u, waits, FALSE, 1000u);
                continue;
            }

            // 活跃控制台会话发生切换：优雅停止旧会话助手
            if (helper.hProcess != nullptr && helper.sessionId != activeSession)
            {
                StopHelperGracefully(helper);
                backoffIndex = 0u;
            }

            // 检测当前助手是否已退出
            if (helper.hProcess != nullptr
                && WaitForSingleObject(helper.hProcess, 0u) == WAIT_OBJECT_0)
            {
                ULONGLONG const runDurationMs = GetTickCount64() - helper.startedAtMs;
                StopHelperGracefully(helper);

                if (runDurationMs >= kHelperHealthyRunMs)
                {
                    backoffIndex = 0u;
                }
                DWORD const delayMs = kBackoffScheduleMs[backoffIndex];
                if (backoffIndex + 1u < kBackoffScheduleMs.size())
                {
                    ++backoffIndex;
                }

                HANDLE waits[2] = { g_serviceStopEvent, g_sessionWakeEvent };
                DWORD const wr = WaitForMultipleObjects(2u, waits, FALSE, delayMs);
                if (wr == WAIT_OBJECT_0)
                {
                    break;
                }
                continue;
            }

            // 按需为活跃控制台会话拉起无界面 SYSTEM + UIAccess 助手
            if (helper.hProcess == nullptr)
            {
                if (!selfExePath.empty()
                    && SpawnHelperForSession(activeSession, selfExePath, workDir, helper))
                {
                    // 成功拉起后进入监视
                }
                else
                {
                    DWORD const delayMs = kBackoffScheduleMs[backoffIndex];
                    if (backoffIndex + 1u < kBackoffScheduleMs.size())
                    {
                        ++backoffIndex;
                    }
                    HANDLE waits[2] = { g_serviceStopEvent, g_sessionWakeEvent };
                    DWORD const wr = WaitForMultipleObjects(2u, waits, FALSE, delayMs);
                    if (wr == WAIT_OBJECT_0)
                    {
                        break;
                    }
                    continue;
                }
            }

            // 守望停止事件、会话切换事件与助手进程退出
            HANDLE waits[3] = { g_serviceStopEvent, g_sessionWakeEvent, helper.hProcess };
            DWORD const wr = WaitForMultipleObjects(3u, waits, FALSE, 1500u);
            if (wr == WAIT_OBJECT_0)
            {
                break;
            }
        }

        ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 3000u);
        StopHelperGracefully(helper);

        CloseHandle(g_serviceStopEvent);
        CloseHandle(g_sessionWakeEvent);
        g_serviceStopEvent = nullptr;
        g_sessionWakeEvent = nullptr;

        ReportServiceStatus(SERVICE_STOPPED, NO_ERROR, 0u);
    }

    int RunScmService()
    {
        std::wstring svcNameBuf(kServiceName);
        SERVICE_TABLE_ENTRYW dispatchTable[2]{};
        dispatchTable[0].lpServiceName = svcNameBuf.data();
        dispatchTable[0].lpServiceProc = ServiceMainProc;
        dispatchTable[1].lpServiceName = nullptr;
        dispatchTable[1].lpServiceProc = nullptr;

        if (StartServiceCtrlDispatcherW(dispatchTable) == FALSE)
        {
            return static_cast<int>(GetLastError());
        }
        return 0;
    }
} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr || argc < 2)
    {
        if (argv != nullptr)
        {
            LocalFree(argv);
        }
        return 2;
    }

    enum class RunMode
    {
        None,
        Service,
        InstallService,
        UninstallService,
        Helper,
    };

    RunMode mode = RunMode::None;
    std::wstring clientExePath;
    bool hasSessionArg = false;
    uint32_t sessionId = 0u;
    uint32_t parentPid = 0u;

    for (int i = 1; i < argc; ++i)
    {
        std::wstring_view const arg(argv[i]);
        if (arg == L"--service")
        {
            mode = RunMode::Service;
        }
        else if (arg == L"--install-service")
        {
            mode = RunMode::InstallService;
        }
        else if (arg == L"--uninstall-service")
        {
            mode = RunMode::UninstallService;
        }
        else if (arg == L"--helper")
        {
            mode = RunMode::Helper;
        }
        else if (arg == L"--client-exe" && (i + 1) < argc)
        {
            clientExePath = argv[++i];
        }
        else if (arg == L"--session" && (i + 1) < argc)
        {
            uint32_t parsed = 0u;
            if (ParseUnsignedInt32(argv[++i], parsed))
            {
                sessionId = parsed;
                hasSessionArg = true;
            }
        }
        else if (arg == L"--parent-pid" && (i + 1) < argc)
        {
            uint32_t parsed = 0u;
            if (ParseUnsignedInt32(argv[++i], parsed))
            {
                parentPid = parsed;
            }
        }
    }

    LocalFree(argv);

    switch (mode)
    {
    case RunMode::Service:
        return RunScmService();

    case RunMode::InstallService:
        return RunInstallService(clientExePath);

    case RunMode::UninstallService:
        return RunUninstallService();

    case RunMode::Helper:
    {
        if (!hasSessionArg)
        {
            DWORD selfSession = 0u;
            if (ProcessIdToSessionId(GetCurrentProcessId(), &selfSession) != FALSE)
            {
                sessionId = selfSession;
            }
            else
            {
                sessionId = WTSGetActiveConsoleSessionId();
            }
        }
        MiDisplay::InputService::InputHelperRuntime runtime(sessionId, parentPid);
        return runtime.Run();
    }

    case RunMode::None:
    default:
        return 2;
    }
}
