#include "pch.h"

#include "Adb.h"
#include "BleProtocol.h"
#include "Config.h"
#include "Util.h"

namespace
{
    // 按显示器地址分桶的独立串行锁池：同一显示器的 I/O 串行（长指令不与轮询交错），
    // 不同显示器互不阻塞（离线显示器的超时不再卡住在线显示器）。
    std::mutex g_addrMapMutex;
    std::unordered_map<std::wstring, std::shared_ptr<std::timed_mutex>> g_addrMutexes;

    std::wstring AddressKey(std::wstring const& address)
    {
        auto utf8 = Util::WideToUtf8(Util::Trim(address));
        if (auto normalized = BleProtocol::NormalizeAdbAddress(utf8))
        {
            return Util::Utf8ToWide(*normalized);
        }
        std::wstring key = Util::Trim(address);
        std::transform(key.begin(), key.end(), key.begin(), [](wchar_t ch) { return static_cast<wchar_t>(towlower(ch)); });
        return key;
    }

    std::shared_ptr<std::timed_mutex> LockForAddress(std::wstring const& address)
    {
        auto key = AddressKey(address);
        std::lock_guard<std::mutex> guard(g_addrMapMutex);
        auto& slot = g_addrMutexes[key];
        if (!slot)
        {
            slot = std::make_shared<std::timed_mutex>();
        }
        return slot;
    }

    std::mutex g_binaryMutex;
    std::optional<std::wstring> g_cachedBinary;

    std::wstring QuoteArgument(std::wstring const& argument)
    {
        // MSVC 运行库的参数解析规则（与 CreateProcess 传参一致）
        if (!argument.empty() && argument.find_first_of(L" \t\n\v\"") == std::wstring::npos)
        {
            return argument;
        }

        std::wstring quoted;
        quoted.push_back(L'"');
        for (auto it = argument.begin();; ++it)
        {
            size_t backslashes = 0;
            while (it != argument.end() && *it == L'\\')
            {
                ++it;
                ++backslashes;
            }
            if (it == argument.end())
            {
                quoted.append(backslashes * 2, L'\\');
                break;
            }
            if (*it == L'"')
            {
                quoted.append(backslashes * 2 + 1, L'\\');
                quoted.push_back(L'"');
            }
            else
            {
                quoted.append(backslashes, L'\\');
                quoted.push_back(*it);
            }
        }
        quoted.push_back(L'"');
        return quoted;
    }

    std::wstring BuildCommandLine(std::wstring const& executable, std::vector<std::wstring> const& arguments)
    {
        std::wstring line = QuoteArgument(executable);
        for (auto const& argument : arguments)
        {
            line.push_back(L' ');
            line += QuoteArgument(argument);
        }
        return line;
    }

    // 非阻塞排空子进程管道：仅在 PeekNamedPipe 确认有可读字节时才调用 ReadFile。
    // 原因：Windows 上首次调用 adb.exe 会派生常驻后台 `adb.exe fork-server server` 守护进程，
    // 该守护进程会继承 stdoutWrite/stderrWrite 句柄且永不退出；若直接阻塞 ReadFile，
    // outReader.join() 将永久挂起并拖住整个进程生命周期。
    void DrainPipeNonBlocking(HANDLE pipe, std::string& output, std::atomic<bool> const& childExited)
    {
        char buffer[4096];
        bool finalGraceChecked = false;
        for (;;)
        {
            DWORD avail = 0;
            if (PeekNamedPipe(pipe, nullptr, 0, nullptr, &avail, nullptr) == FALSE)
            {
                break; // 写端已全部关闭（ERROR_BROKEN_PIPE）
            }
            if (avail > 0)
            {
                finalGraceChecked = false;
                DWORD toRead = std::min<DWORD>(static_cast<DWORD>(sizeof(buffer)), avail);
                DWORD read = 0;
                if (ReadFile(pipe, buffer, toRead, &read, nullptr) == FALSE || read == 0)
                {
                    break;
                }
                output.append(buffer, read);
                continue;
            }
            if (childExited.load())
            {
                if (finalGraceChecked)
                {
                    break;
                }
                finalGraceChecked = true;
                Sleep(10);
                continue;
            }
            Sleep(5);
        }
    }

    std::optional<std::wstring> FindAdb()
    {
        std::vector<std::wstring> candidates;

        // 1. 隔离目录 <exeDir>\tools\adb.exe 优先（§1.2.2：防止 {app} 加入用户 PATH 后遮蔽系统 Android SDK adb）
        //    同时保留 <exeDir>\adb.exe 与 platform-tools\adb.exe 作为开发构建目录回退。
        auto exeDirectory = Util::ExeDirectory();
        candidates.push_back(Util::JoinPath(exeDirectory, L"tools\\adb.exe"));
        candidates.push_back(Util::JoinPath(exeDirectory, L"adb.exe"));
        candidates.push_back(Util::JoinPath(exeDirectory, L"platform-tools\\adb.exe"));

        // 2. PATH
        wchar_t pathBuffer[MAX_PATH * 4]{};
        DWORD found = SearchPathW(nullptr, L"adb.exe", nullptr, static_cast<DWORD>(std::size(pathBuffer)), pathBuffer, nullptr);
        if (found > 0 && found < std::size(pathBuffer))
        {
            candidates.emplace_back(pathBuffer, found);
        }

        // 3. 常见安装位置
        auto localAppData = Util::EnvironmentPath(L"LOCALAPPDATA");
        auto userProfile = Util::EnvironmentPath(L"USERPROFILE");
        auto programData = Util::EnvironmentPath(L"ProgramData");
        if (!localAppData.empty())
        {
            candidates.push_back(Util::JoinPath(localAppData, L"Android\\Sdk\\platform-tools\\adb.exe"));
            candidates.push_back(Util::JoinPath(localAppData, L"Microsoft\\WinGet\\Links\\adb.exe"));
        }
        if (!userProfile.empty())
        {
            auto scoop = Util::JoinPath(userProfile, L"scoop");
            auto apps = Util::JoinPath(scoop, L"apps");
            candidates.push_back(Util::JoinPath(scoop, L"shims\\adb.exe"));
            candidates.push_back(Util::JoinPath(apps, L"android-clt\\current\\platform-tools\\adb.exe"));
            candidates.push_back(Util::JoinPath(apps, L"android-platform-tools\\current\\platform-tools\\adb.exe"));
            candidates.push_back(Util::JoinPath(apps, L"adb\\current\\adb.exe"));
        }
        if (!programData.empty())
        {
            candidates.push_back(Util::JoinPath(programData, L"chocolatey\\bin\\adb.exe"));
        }
        candidates.emplace_back(L"C:\\platform-tools\\adb.exe");
        candidates.emplace_back(L"C:\\Android\\platform-tools\\adb.exe");

        for (auto const& candidate : candidates)
        {
            if (Util::FileExists(candidate))
            {
                return candidate;
            }
        }
        return std::nullopt;
    }

    std::wstring DiagnoseFailure(std::wstring const& connectOut, std::wstring const& stateOut, std::wstring const& address)
    {
        auto combined = connectOut + L"\n" + stateOut;
        if (combined.find(L"unauthorized") != std::wstring::npos)
        {
            return L"请在显示器弹窗中允许 ADB 调试授权";
        }
        if (combined.find(L"refused") != std::wstring::npos || combined.find(L"10061") != std::wstring::npos)
        {
            return L"显示器拒绝连接（请确认已开启网络 ADB 调试）";
        }
        return L"ADB 离线（" + address + L"）";
    }
}

std::optional<std::wstring> Adb::Binary()
{
    std::lock_guard<std::mutex> lock(g_binaryMutex);
    if (g_cachedBinary)
    {
        return g_cachedBinary;
    }
    auto found = FindAdb();
    if (found)
    {
        g_cachedBinary = found;
    }
    return found;
}

void Adb::InvalidateBinary()
{
    std::lock_guard<std::mutex> lock(g_binaryMutex);
    g_cachedBinary.reset();
}

ProcResult Adb::Run(std::wstring const& executable, std::vector<std::wstring> const& arguments, int timeoutMs)
{
    ProcResult result;

    SECURITY_ATTRIBUTES attributes{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    HANDLE stdoutRead = nullptr;
    HANDLE stdoutWrite = nullptr;
    HANDLE stderrRead = nullptr;
    HANDLE stderrWrite = nullptr;
    if (CreatePipe(&stdoutRead, &stdoutWrite, &attributes, 0) == FALSE)
    {
        return result;
    }
    if (CreatePipe(&stderrRead, &stderrWrite, &attributes, 0) == FALSE)
    {
        CloseHandle(stdoutRead);
        CloseHandle(stdoutWrite);
        return result;
    }
    SetHandleInformation(stdoutRead, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(stderrRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOEXW startupEx{};
    startupEx.StartupInfo.cb = sizeof(STARTUPINFOEXW);
    startupEx.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startupEx.StartupInfo.wShowWindow = SW_HIDE;
    startupEx.StartupInfo.hStdOutput = stdoutWrite;
    startupEx.StartupInfo.hStdError = stderrWrite;
    startupEx.StartupInfo.hStdInput = nullptr;

    // 显式指定仅继承当前调用的 stdoutWrite / stderrWrite 两个句柄，防止多线程并发执行 adb 时跨线程互相泄漏管道句柄
    HANDLE inheritedHandles[2] = { stdoutWrite, stderrWrite };
    std::vector<BYTE> attrListBuffer;
    bool hasAttrList = false;
    SIZE_T attrListSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrListSize);
    if (attrListSize > 0)
    {
        attrListBuffer.resize(attrListSize);
        auto attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrListBuffer.data());
        if (InitializeProcThreadAttributeList(attrList, 1, 0, &attrListSize) != FALSE)
        {
            if (UpdateProcThreadAttribute(
                    attrList,
                    0,
                    PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                    inheritedHandles,
                    sizeof(inheritedHandles),
                    nullptr,
                    nullptr) != FALSE)
            {
                startupEx.lpAttributeList = attrList;
                hasAttrList = true;
            }
            else
            {
                DeleteProcThreadAttributeList(attrList);
            }
        }
    }

    PROCESS_INFORMATION process{};
    std::wstring commandLine = BuildCommandLine(executable, arguments);
    DWORD createFlags = CREATE_NO_WINDOW | (hasAttrList ? EXTENDED_STARTUPINFO_PRESENT : 0);
    LPSTARTUPINFOW startupPtr = hasAttrList
        ? &startupEx.StartupInfo
        : reinterpret_cast<LPSTARTUPINFOW>(&startupEx.StartupInfo);
    if (!hasAttrList)
    {
        startupEx.StartupInfo.cb = sizeof(STARTUPINFOW);
    }

    BOOL created = CreateProcessW(executable.c_str(), commandLine.data(), nullptr, nullptr, TRUE, createFlags,
        nullptr, nullptr, startupPtr, &process);

    if (hasAttrList && startupEx.lpAttributeList)
    {
        DeleteProcThreadAttributeList(startupEx.lpAttributeList);
    }

    CloseHandle(stdoutWrite);
    CloseHandle(stderrWrite);

    if (created == FALSE)
    {
        CloseHandle(stdoutRead);
        CloseHandle(stderrRead);
        return result;
    }

    // 后台非阻塞排空两个管道：既避免 64KB 缓冲写满死锁，又避免 adb server 守护进程继承写句柄导致永久挂起
    std::atomic<bool> childExited{ false };
    std::string outBytes;
    std::string errBytes;
    std::thread outReader([&outBytes, stdoutRead, &childExited] { DrainPipeNonBlocking(stdoutRead, outBytes, childExited); });
    std::thread errReader([&errBytes, stderrRead, &childExited] { DrainPipeNonBlocking(stderrRead, errBytes, childExited); });

    DWORD wait = WaitForSingleObject(process.hProcess, static_cast<DWORD>(timeoutMs > 0 ? timeoutMs : 1));
    bool timedOut = wait == WAIT_TIMEOUT;
    if (timedOut)
    {
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 1000);
    }
    childExited.store(true);
    DWORD exitCode = 0;
    GetExitCodeProcess(process.hProcess, &exitCode);

    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    outReader.join();
    errReader.join();
    CloseHandle(stdoutRead);
    CloseHandle(stderrRead);

    if (timedOut)
    {
        result.exitCode = -1;
        result.output.clear();
        result.errorOutput.clear();
        return result;
    }

    result.exitCode = static_cast<int>(exitCode);
    result.output = Util::Trim(Util::Utf8ToWide(outBytes));
    result.errorOutput = Util::Trim(Util::Utf8ToWide(errBytes));
    return result;
}

std::optional<ProcResult> Adb::Exec(std::wstring const& address, std::vector<std::wstring> const& arguments, int timeoutMs)
{
    auto binary = Binary();
    if (!binary || address.empty())
    {
        return std::nullopt;
    }

    std::vector<std::wstring> full;
    full.reserve(arguments.size() + 2);
    full.push_back(L"-s");
    full.push_back(address);
    full.insert(full.end(), arguments.begin(), arguments.end());

    auto addressMutex = LockForAddress(address);
    std::lock_guard<std::timed_mutex> lock(*addressMutex);
    return Run(*binary, full, timeoutMs);
}

std::vector<std::wstring> Adb::ConnectedDevices()
{
    std::vector<std::wstring> devices;
    auto binary = Binary();
    if (!binary)
    {
        return devices;
    }

    // `adb devices` 不针对单台设备，不占用任何显示器的串行锁
    auto result = Run(*binary, { L"devices" }, 3000);
    if (result.exitCode != 0)
    {
        return devices;
    }

    size_t pos = 0;
    while (pos < result.output.size())
    {
        auto newline = result.output.find(L'\n', pos);
        auto line = Util::Trim(result.output.substr(pos, newline == std::wstring::npos ? std::wstring::npos : newline - pos));
        pos = newline == std::wstring::npos ? result.output.size() : newline + 1;

        auto separator = line.find_first_of(L" \t");
        if (separator == std::wstring::npos)
        {
            continue;
        }
        auto serial = line.substr(0, separator);
        auto state = Util::Trim(line.substr(separator + 1));
        if (state != L"device" || serial.find(L':') == std::wstring::npos)
        {
            continue;
        }
        if (auto normalized = BleProtocol::NormalizeAdbAddress(Util::WideToUtf8(serial)))
        {
            auto wide = Util::Utf8ToWide(*normalized);
            if (std::find(devices.begin(), devices.end(), wide) == devices.end())
            {
                devices.push_back(std::move(wide));
            }
        }
    }
    return devices;
}

void Adb::RestartServer()
{
    auto binary = Binary();
    if (!binary)
    {
        return;
    }
    Run(*binary, { L"kill-server" }, 5000);
    Run(*binary, { L"start-server" }, 8000);
}

bool Adb::Connect(std::wstring const& address)
{
    return Probe(address).online;
}

Adb::ProbeResult Adb::Probe(std::wstring const& address)
{
    ProbeResult probe;
    auto binary = Binary();
    if (!binary || address.empty())
    {
        probe.errorDetail = L"未找到 adb";
        return probe;
    }

    auto addressMutex = LockForAddress(address);
    std::lock_guard<std::timed_mutex> lock(*addressMutex);

    // 若已处于 device 状态，直接采样真实单次命令往返延迟
    auto started = std::chrono::steady_clock::now();
    auto state = Run(*binary, { L"-s", address, L"get-state" }, 2000);
    if (state.output == L"device")
    {
        auto pingStarted = std::chrono::steady_clock::now();
        auto echo = Run(*binary, { L"-s", address, L"shell", L"true" }, 2500);
        auto elapsedMs = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - pingStarted).count());
        if (echo.exitCode == 0)
        {
            probe.online = true;
            probe.latencyMs = std::max(1, elapsedMs);
            return probe;
        }
    }

    auto conn = Run(*binary, { L"connect", address }, 3000);
    started = std::chrono::steady_clock::now();
    state = Run(*binary, { L"-s", address, L"get-state" }, 2500);
    if (state.output == L"device")
    {
        auto pingStarted = std::chrono::steady_clock::now();
        auto echo = Run(*binary, { L"-s", address, L"shell", L"true" }, 2500);
        auto elapsedMs = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - (echo.exitCode == 0 ? pingStarted : started)).count());
        probe.online = true;
        probe.latencyMs = std::max(1, elapsedMs);
        return probe;
    }

    probe.online = false;
    probe.errorDetail = DiagnoseFailure(
        conn.output + L" " + conn.errorOutput,
        state.output + L" " + state.errorOutput,
        address);
    return probe;
}

std::optional<std::wstring> Adb::Shell(std::wstring const& address, std::wstring const& command, int timeoutMs)
{
    auto result = Exec(address, { L"shell", command }, timeoutMs);
    // 超时（exitCode == -1）或远端命令非零退出一律视为失败，避免上层把空串当成功而无法切换到 BLE 兜底
    if (!result || result->exitCode != 0)
    {
        return std::nullopt;
    }
    return result->output;
}

bool Adb::WithDeviceShell(std::wstring const& address, std::chrono::steady_clock::time_point deadline,
                          std::function<bool(ShellCall const&)> const& operation)
{
    using namespace std::chrono;
    auto const serial = BleProtocol::NormalizeAdbAddress(Util::WideToUtf8(address));
    if (!serial) return false;
    auto binary = Binary();
    if (!binary) return false;
    auto const device = Util::Utf8ToWide(*serial);
    auto addressMutex = LockForAddress(device);
    std::unique_lock<std::timed_mutex> lock(*addressMutex, deadline);
    if (!lock.owns_lock() || steady_clock::now() >= deadline) return false;
    bool triedReconnect = false;
    return operation([&](std::wstring const& command, int timeoutMs) -> std::optional<std::wstring> {
        auto runOnce = [&]() -> std::optional<ProcResult> {
            auto const remaining = duration_cast<milliseconds>(deadline - steady_clock::now()).count();
            if (remaining <= 0 || timeoutMs <= 0) return std::nullopt;
            return Run(*binary, { L"-s", device, L"shell", command },
                       remaining < timeoutMs ? static_cast<int>(remaining) : timeoutMs);
        };
        auto result = runOnce();
        if (!result) return std::nullopt;
        if (result->exitCode != 0 && !triedReconnect && steady_clock::now() < deadline)
        {
            auto const& err = result->errorOutput;
            bool const transportDropped = err.find(L"not found") != std::wstring::npos
                || err.find(L"offline") != std::wstring::npos
                || err.find(L"closed") != std::wstring::npos
                || err.find(L"no devices") != std::wstring::npos
                || (result->output.empty() && err.empty());
            if (transportDropped)
            {
                triedReconnect = true;
                auto const remaining = duration_cast<milliseconds>(deadline - steady_clock::now()).count();
                if (remaining > 300)
                {
                    int const connTimeout = static_cast<int>((std::min<long long>)(remaining - 200, 2000LL));
                    Run(*binary, { L"connect", device }, connTimeout);
                    result = runOnce();
                    if (!result) return std::nullopt;
                }
            }
        }
        if (result->exitCode != 0 || steady_clock::now() >= deadline) return std::nullopt;
        return result->output;
    });
}

bool Adb::Push(std::wstring const& address, std::wstring const& localPath, std::wstring const& remotePath)
{
    auto result = Exec(address, { L"push", localPath, remotePath }, 10000);
    return result && result->exitCode == 0;
}

std::optional<std::wstring> Adb::TvServiceRun(std::wstring const& address, std::vector<std::wstring> const& parts)
{
    return Shell(address, TvServiceCommand(parts));
}

std::optional<ProcResult> Adb::Exec(std::vector<std::wstring> const& arguments, int timeoutMs)
{
    auto address = Config::DeviceAddress();
    return address ? Exec(*address, arguments, timeoutMs) : std::nullopt;
}

bool Adb::Connect()
{
    auto address = Config::DeviceAddress();
    return address ? Connect(*address) : false;
}

std::optional<std::wstring> Adb::Shell(std::wstring const& command, int timeoutMs)
{
    auto address = Config::DeviceAddress();
    return address ? Shell(*address, command, timeoutMs) : std::nullopt;
}

bool Adb::Push(std::wstring const& localPath, std::wstring const& remotePath)
{
    auto address = Config::DeviceAddress();
    return address ? Push(*address, localPath, remotePath) : false;
}

std::optional<std::wstring> Adb::TvServiceRun(std::vector<std::wstring> const& parts)
{
    auto address = Config::DeviceAddress();
    return address ? TvServiceRun(*address, parts) : std::nullopt;
}
