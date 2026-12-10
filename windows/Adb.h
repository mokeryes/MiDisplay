#pragma once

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
//   * 所有设备 I/O 串行执行（长指令不会与轮询交错）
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

    ProcResult Run(std::wstring const& executable, std::vector<std::wstring> const& arguments, int timeoutMs);

    // 指定目标地址接口（多显示器）
    std::optional<ProcResult> Exec(std::wstring const& address, std::vector<std::wstring> const& arguments, int timeoutMs = 3000);
    bool Connect(std::wstring const& address);
    ProbeResult Probe(std::wstring const& address);
    std::optional<std::wstring> Shell(std::wstring const& address, std::wstring const& command, int timeoutMs = 3000);
    bool Push(std::wstring const& address, std::wstring const& localPath, std::wstring const& remotePath);
    std::optional<std::wstring> TvServiceRun(std::wstring const& address, std::vector<std::wstring> const& parts);

    // 兼容当前选中显示器的便捷重载
    std::optional<ProcResult> Exec(std::vector<std::wstring> const& arguments, int timeoutMs = 3000);
    bool Connect();
    std::optional<std::wstring> Shell(std::wstring const& command, int timeoutMs = 3000);
    bool Push(std::wstring const& localPath, std::wstring const& remotePath);
    std::optional<std::wstring> TvServiceRun(std::vector<std::wstring> const& parts);
}
