#pragma once

// 滚动脱敏诊断日志（对标 macos/Sources/Core/AppLogger.swift）。
//
// - 默认目录：%LOCALAPPDATA%\MiDisplay\Logs\midisplay.log（单测可传入任意临时目录）
// - 纯 C++20 + std::filesystem 实现，可在 macOS clang++ 下直接单测真实文件轮转/合并导出
// - 单文件上限 2 MB，最多 4 个历史备份（.1 .. .4，总上限 10 MB）
// - 蓝牙配对密钥（AUTH <token> / token_hex / "bleToken":"..." / token=...）自动脱敏为 [REDACTED]

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace MiDisplay
{
    enum class LogLevel : int
    {
        Debug = 0,
        Info = 1,
        Warn = 2,
        Error = 3,
    };

    enum class LogCategory : int
    {
        App = 0,
        DisplayPower,
        Topology,
        Ble,
        Adb,
        Input,
        Hotkey,
        Updater,
        Peer,
    };

    std::string_view LogLevelTag(LogLevel level) noexcept;
    std::string_view LogCategoryName(LogCategory category) noexcept;

    struct AppLoggerOptions
    {
        // 为空则使用 AppLogger::DefaultLogDirectory()
        std::filesystem::path directory{};
        std::string fileName{ "midisplay.log" };
        std::uint64_t maxFileSizeBytes{ 2ull * 1024ull * 1024ull };
        int maxBackupCount{ 4 };
        bool debugEnabled{ false };
        // 仅 Windows 有效：同步镜像到 OutputDebugString
        bool mirrorToDebugger{ true };
    };

    class AppLogger
    {
    public:
        static constexpr std::uint64_t kDefaultMaxFileSizeBytes = 2ull * 1024ull * 1024ull;
        static constexpr int kDefaultMaxBackupCount = 4;
        static constexpr std::uint64_t kDefaultMaxTotalSizeBytes =
            kDefaultMaxFileSizeBytes * (kDefaultMaxBackupCount + 1);

        explicit AppLogger(AppLoggerOptions options = {});
        ~AppLogger();
        AppLogger(AppLogger const&) = delete;
        AppLogger& operator=(AppLogger const&) = delete;

        // 仅用于低延迟线程。覆盖其嵌套回调，离开作用域时不阻塞等盘。
        class ScopedAsyncLog
        {
        public:
            explicit ScopedAsyncLog(bool enabled) noexcept;
            ~ScopedAsyncLog();
            ScopedAsyncLog(ScopedAsyncLog const&) = delete;
            ScopedAsyncLog& operator=(ScopedAsyncLog const&) = delete;
        private:
            bool previous;
        };

        // 进程级单例（默认目录、默认参数）
        static AppLogger& Shared();

        // %LOCALAPPDATA%\MiDisplay\Logs（无该环境变量时回退到系统临时目录下的 MiDisplay/Logs）
        static std::filesystem::path DefaultLogDirectory();

        // 敏感信息脱敏：不误伤普通错误文本 / IP / 设备短 ID
        static std::string Sanitize(std::string_view message);

        // 0 -> "0 KB"；<1 MB -> "N KB"；否则 "X.Y MB"
        static std::string FormatByteSize(std::uint64_t bytes);

        // 启动构建指纹头（Version + Git Short SHA + Arch + OS Build）
        static std::string BuildGitCommit();
        static std::string BuildStartupFingerprintHeader();

        bool IsDebugEnabled() const noexcept { return m_debugEnabled.load(); }
        void SetDebugEnabled(bool enabled) noexcept { m_debugEnabled.store(enabled); }

        // 写入 API（Debug 在 debugEnabled=false 时被忽略；消息写入前自动脱敏并压平换行）
        void Log(LogLevel level, LogCategory category, std::string_view message);
        void Debug(std::string_view message, LogCategory category = LogCategory::App);
        void Info(std::string_view message, LogCategory category = LogCategory::App);
        void Warn(std::string_view message, LogCategory category = LogCategory::App);
        void Error(std::string_view message, LogCategory category = LogCategory::App);

        // 等待调用前已入队的异步行。普通线程的写入仍同步完成。
        void Flush() const noexcept;

        // 诊断操作
        std::filesystem::path LogDirectory() const { return m_directory; }
        std::filesystem::path ActiveLogFile() const { return m_activeFile; }
        std::filesystem::path DiagnosticSummaryFile() const;
        bool WriteRuntimeDiagnosticSummary(std::string_view summary);
        std::string ReadRuntimeDiagnosticSummary() const;
        std::vector<std::filesystem::path> LogFilesOldestFirst() const;
        std::uint64_t TotalLogSizeBytes() const;
        std::vector<std::string> ReadRecentLines(std::size_t maxLines = 200) const;

        // 按从旧到新合并 备份(.N .. .1) + 当前日志，并在头部写入（同样脱敏的）诊断摘要。
        bool ExportCombinedLog(std::filesystem::path const& destFile, std::string_view diagnosticHeader);

        // 删除当前日志与全部备份
        void ClearLogs();

    private:
        std::filesystem::path BackupFile(int index) const;
        std::vector<std::filesystem::path> LogFilesOldestFirstLocked() const;
        static std::uint64_t FileSizeOrZero(std::filesystem::path const& file);
        void WriteLine(std::string const& line);
        void AppendLocked(std::string const& data);
        void RotateLocked();
        static std::string FormatLine(LogLevel level, LogCategory category, std::string_view sanitized);

        std::filesystem::path m_directory;
        std::filesystem::path m_activeFile;
        std::string m_fileName;
        std::uint64_t m_maxFileSizeBytes;
        int m_maxBackupCount;
        bool m_mirrorToDebugger;
        std::atomic<bool> m_debugEnabled;
        mutable std::mutex m_mutex;
        struct AsyncWriter;
        std::unique_ptr<AsyncWriter> m_async;
    };
}
