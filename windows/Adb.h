#pragma once

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

struct ProcResult
{
    int exitCode{ -1 };
    std::wstring output;      // 去掉首尾空白的 stdout
    std::wstring errorOutput; // 去掉首尾空白的 stderr
};

// 与 macOS 版一一对应的 adb 封装（支持多显示器按指定 address 独立操作）：
//   * 按显示器 address 分桶串行：同一显示器的 I/O 串行执行（长指令不会与轮询交错），
//     不同显示器互不阻塞（离线显示器超时不影响在线显示器）
//   * 每次调用都有超时，超时直接杀进程（adb 碰上网络抖动可能无限挂起）
namespace Adb
{
    struct ProbeResult
    {
        bool online{ false };
        std::optional<int> latencyMs;
        std::wstring errorDetail;
    };

    std::optional<std::wstring> Binary();
    void InvalidateBinary();

    // 解析 `adb devices` 中状态为 device 且形如 IPv4:port 的规范化地址列表
    std::vector<std::wstring> ConnectedDevices();
    // kill-server + start-server
    void RestartServer();

    ProcResult Run(std::wstring const& executable, std::vector<std::wstring> const& arguments, int timeoutMs);

    // 指定目标地址接口（多显示器）
    std::optional<ProcResult> Exec(std::wstring const& address, std::vector<std::wstring> const& arguments, int timeoutMs = 3000);
    bool Connect(std::wstring const& address);
    ProbeResult Probe(std::wstring const& address);
    std::optional<std::wstring> Shell(std::wstring const& address, std::wstring const& command, int timeoutMs = 3000);

    // A single bounded per-device turn for commands that must be read back before
    // releasing the address lock. The callback is synchronous; never retain shell.
    using ShellCall = std::function<std::optional<std::wstring>(std::wstring const&, int)>;
    bool WithDeviceShell(std::wstring const& address, std::chrono::steady_clock::time_point deadline,
                         std::function<bool(ShellCall const&)> const& operation);

    inline std::wstring TvServiceCommand(std::vector<std::wstring> const& parts)
    {
        std::wstring command = L"service call TvService 3 s16 \"sh -c eval";
        for (auto const& part : parts)
        {
            command += L"\\${IFS}";
            command += part;
        }
        return command + L"\"";
    }
    bool Push(std::wstring const& address, std::wstring const& localPath, std::wstring const& remotePath);
    std::optional<std::wstring> TvServiceRun(std::wstring const& address, std::vector<std::wstring> const& parts);

    // 兼容当前选中显示器的便捷重载
    std::optional<ProcResult> Exec(std::vector<std::wstring> const& arguments, int timeoutMs = 3000);
    bool Connect();
    std::optional<std::wstring> Shell(std::wstring const& command, int timeoutMs = 3000);
    bool Push(std::wstring const& localPath, std::wstring const& remotePath);
    std::optional<std::wstring> TvServiceRun(std::vector<std::wstring> const& parts);
}
