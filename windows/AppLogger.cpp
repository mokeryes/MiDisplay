#include "AppLogger.h"
#include "Version.h"

#if defined(__has_include)
#if __has_include("obj/MiDisplayGitSha.h")
#include "obj/MiDisplayGitSha.h"
#endif
#endif
#ifndef MIDISPLAY_GIT_SHA
#define MIDISPLAY_GIT_SHA "unknown"
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iterator>
#include <regex>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace MiDisplay
{
    std::string_view LogLevelTag(LogLevel level) noexcept
    {
        switch (level)
        {
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info: return "INFO";
        case LogLevel::Warn: return "WARN";
        case LogLevel::Error: return "ERROR";
        }
        return "INFO";
    }

    std::string_view LogCategoryName(LogCategory category) noexcept
    {
        switch (category)
        {
        case LogCategory::App: return "App";
        case LogCategory::DisplayPower: return "DisplayPower";
        case LogCategory::Topology: return "Topology";
        case LogCategory::Ble: return "BLE";
        case LogCategory::Adb: return "ADB";
        case LogCategory::Input: return "Input";
        case LogCategory::Hotkey: return "Hotkey";
        case LogCategory::Updater: return "Updater";
        case LogCategory::Peer: return "Peer";
        }
        return "App";
    }

    namespace
    {
        thread_local bool useAsyncLog = false;
        constexpr std::string_view kRedacted = "[REDACTED]";

        std::string ToLowerAscii(std::string_view text)
        {
            std::string out(text);
            for (auto& ch : out)
            {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            return out;
        }

        // 以回调替换正则的全部匹配；回调返回 nullopt 表示保持原文
        template <typename Fn>
        std::string ReplaceAll(std::string const& text, std::regex const& re, Fn&& fn)
        {
            std::string out;
            out.reserve(text.size());
            auto begin = std::sregex_iterator(text.begin(), text.end(), re);
            auto end = std::sregex_iterator();
            std::size_t last = 0;
            for (auto it = begin; it != end; ++it)
            {
                std::smatch const& m = *it;
                auto pos = static_cast<std::size_t>(m.position(0));
                out.append(text, last, pos - last);
                out.append(fn(m));
                last = pos + static_cast<std::size_t>(m.length(0));
            }
            out.append(text, last, std::string::npos);
            return out;
        }

        bool IsQuoted(std::string const& value, char quote)
        {
            return value.size() >= 2 && value.front() == quote && value.back() == quote;
        }

        // 保留引号外形，仅替换值本体
        std::string RedactValue(std::string const& value)
        {
            if (IsQuoted(value, '"')) return std::string("\"") + std::string(kRedacted) + "\"";
            if (IsQuoted(value, '\'')) return std::string("'") + std::string(kRedacted) + "'";
            return std::string(kRedacted);
        }

        bool AlreadyRedacted(std::string const& value)
        {
            // 裸值时正则会在 ']' 处截断，因此同时识别 "[REDACTED" 与 "[REDACTED]"
            return value.find("[REDACTED") != std::string::npos;
        }

        // key=value / "key":"value"，key 以 token 结尾（bleToken / token / auth_token ...）
        std::regex const& KeyTokenRegex()
        {
            static std::regex const re(
                R"(([A-Za-z0-9_]*token["']?\s*[:=]\s*)("[^"\r\n]*"|'[^'\r\n]*'|[^\s,;}\])&"']+))",
                std::regex::ECMAScript | std::regex::icase);
            return re;
        }

        // token_hex <hex> / token_hex=<hex>（adb --es token_hex <hex>）。仅匹配 >= 8 位十六进制，避免误伤普通词。
        std::regex const& TokenHexRegex()
        {
            static std::regex const re(
                R"((\btoken_hex(?:\s*[:=]\s*|\s+))([0-9A-Fa-f]{8,})(?![0-9A-Za-z_]))",
                std::regex::ECMAScript | std::regex::icase);
            return re;
        }

        // AUTH <token>（BLE 命令行）。大小写敏感，避免把普通英文 auth 当命令。
        std::regex const& AuthRegex()
        {
            static std::regex const re(
                R"(\b(AUTH[ \t]+)("[^"\r\n]*"|'[^'\r\n]*'|[^\s,;]+))",
                std::regex::ECMAScript);
            return re;
        }

        bool IsAuthStatusWord(std::string const& value)
        {
            static constexpr std::string_view kWords[] = {
                "ok", "failed", "fail", "failure", "error", "errors", "timeout", "timed", "required",
                "rejected", "denied", "success", "succeeded", "response", "command", "request",
                "step", "state", "status", "result", "and", "or", "the", "is", "was", "to", "for",
                "with", "after", "before", "retry", "unauthorized", "invalid", "missing", "expired",
            };
            auto lower = ToLowerAscii(value);
            while (!lower.empty() && (lower.back() == ':' || lower.back() == '.' || lower.back() == '!' ||
                lower.back() == '?' || lower.back() == ')'))
            {
                lower.pop_back();
            }
            return std::any_of(std::begin(kWords), std::end(kWords),
                [&](std::string_view w) { return lower == w; });
        }

        std::string FormatTimestamp()
        {
            using namespace std::chrono;
            auto now = system_clock::now();
            auto ms = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
            std::time_t t = system_clock::to_time_t(now);
            std::tm tmv{};
#ifdef _WIN32
            localtime_s(&tmv, &t);
#else
            localtime_r(&t, &tmv);
#endif
            char buf[40]{};
            std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
                tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
                static_cast<int>(ms));
            return buf;
        }

        std::string ReplaceAllLiteral(std::string text, std::string_view from, std::string_view to)
        {
            std::size_t pos = 0;
            while ((pos = text.find(from, pos)) != std::string::npos)
            {
                text.replace(pos, from.size(), to);
                pos += to.size();
            }
            return text;
        }

        bool ReadWholeFile(fs::path const& file, std::string& out)
        {
            std::ifstream in(file, std::ios::binary);
            if (!in) return false;
            out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            return true;
        }

        constexpr std::size_t kMaxRuntimeDiagSummaryBytes = 64u * 1024u;

        std::size_t Utf8ExpectedSequenceLength(unsigned char lead) noexcept
        {
            if ((lead & 0x80u) == 0x00u) return 1; // 0xxxxxxx (ASCII)
            if ((lead & 0xE0u) == 0xC0u) return 2; // 110xxxxx
            if ((lead & 0xF0u) == 0xE0u) return 3; // 1110xxxx
            if ((lead & 0xF8u) == 0xF0u) return 4; // 11110xxx
            return 0; // continuation byte (10xxxxxx) or invalid 0xF8..0xFF
        }

        // UTF-8 安全字节截断：确保返回切片严格 <= maxBytes 且绝不从多字节字符延续字节 (0x80..0xBF) 中间截断
        std::string_view TruncateUtf8Safe(std::string_view text, std::size_t maxBytes) noexcept
        {
            if (maxBytes == 0 || text.empty()) return {};
            if (text.size() <= maxBytes) return text;

            std::size_t len = maxBytes;
            std::size_t leadPos = len;
            std::size_t scanned = 0;
            while (leadPos > 0
                && scanned < 3
                && (static_cast<unsigned char>(text[leadPos - 1]) & 0xC0u) == 0x80u)
            {
                --leadPos;
                ++scanned;
            }
            if (leadPos == 0)
            {
                return {};
            }

            std::size_t const start = leadPos - 1;
            unsigned char const lead = static_cast<unsigned char>(text[start]);
            std::size_t const expected = Utf8ExpectedSequenceLength(lead);
            std::size_t const have = len - start;
            if (expected == 0 || have < expected)
            {
                return text.substr(0, start);
            }
            return text.substr(0, len);
        }

        std::string SanitizeMultiline(std::string_view text)
        {
            if (text.empty()) return {};
            std::string out;
            out.reserve(text.size());
            std::size_t pos = 0;
            while (pos < text.size())
            {
                auto nl = text.find('\n', pos);
                bool hasNl = (nl != std::string_view::npos);
                std::string_view line = hasNl ? text.substr(pos, nl - pos) : text.substr(pos);
                if (!line.empty() && line.back() == '\r')
                {
                    line.remove_suffix(1);
                }
                out += AppLogger::Sanitize(line);
                if (hasNl)
                {
                    out.push_back('\n');
                    pos = nl + 1;
                }
                else
                {
                    break;
                }
            }
            return out;
        }

        char const* BuildArchitectureName() noexcept
        {
#if defined(_M_ARM64) || defined(__aarch64__)
            return "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
            return "x64";
#elif defined(_M_IX86) || defined(__i386__)
            return "x86";
#else
            return "unknown";
#endif
        }

        std::string QueryOsBuildDescription()
        {
#ifdef _WIN32
            struct RtlOsVersionInfoExW
            {
                ULONG dwOSVersionInfoSize;
                ULONG dwMajorVersion;
                ULONG dwMinorVersion;
                ULONG dwBuildNumber;
                ULONG dwPlatformId;
                WCHAR szCSDVersion[128];
                USHORT wServicePackMajor;
                USHORT wServicePackMinor;
                USHORT wSuiteMask;
                UCHAR wProductType;
                UCHAR wReserved;
            };
            using RtlGetVersionFn = LONG(WINAPI*)(RtlOsVersionInfoExW*);
            if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
            {
                auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
                if (fn)
                {
                    RtlOsVersionInfoExW vi{};
                    vi.dwOSVersionInfoSize = sizeof(vi);
                    if (fn(&vi) == 0)
                    {
                        char buf[96]{};
                        std::snprintf(buf, sizeof(buf), "Windows %lu.%lu (Build %lu)",
                            static_cast<unsigned long>(vi.dwMajorVersion),
                            static_cast<unsigned long>(vi.dwMinorVersion),
                            static_cast<unsigned long>(vi.dwBuildNumber));
                        return buf;
                    }
                }
            }
            return "Windows (Build unknown)";
#else
            return "POSIX (test-stub)";
#endif
        }
    }

    AppLogger::ScopedAsyncLog::ScopedAsyncLog(bool enabled) noexcept
        : previous(std::exchange(useAsyncLog, enabled))
    {
    }

    AppLogger::ScopedAsyncLog::~ScopedAsyncLog()
    {
        useAsyncLog = previous;
    }

    // 读控制通道的线程不持有日志文件锁，也不调用 OutputDebugString。
    // 单写线程在队列锁外写盘。生产者和正在写出的批次各有同一上限。
    struct AppLogger::AsyncWriter
    {
        static constexpr std::size_t maxLines = 256;
        static constexpr std::size_t maxBytes = 512 * 1024;
        std::mutex gate;
        std::condition_variable ready, drained;
        std::thread worker;
        std::vector<std::string> pending;
        std::size_t bytes{}, dropped{};
        std::uint64_t submitted{}, completed{};
        bool stopping{};

        void Enqueue(AppLogger& logger, std::string line) noexcept
        {
            try
            {
                std::lock_guard lock(gate);
                if (!worker.joinable()) worker = std::thread([this, &logger] { Run(logger); });
                if (pending.size() >= maxLines || line.size() > maxBytes - bytes)
                    ++dropped;
                else
                {
                    pending.push_back(std::move(line));
                    bytes += pending.back().size();
                }
                ++submitted;
                ready.notify_one();
            }
            catch (...) {} // 资源不足时不在输入线程回退到同步写盘
        }

        void Run(AppLogger& logger)
        {
            std::vector<std::string> batch;
            for (;;)
            {
                std::unique_lock lock(gate);
                ready.wait(lock, [&] { return stopping || completed != submitted; });
                if (completed == submitted) return;
                batch.swap(pending);
                bytes = 0;
                auto const lost = std::exchange(dropped, 0);
                auto const through = submitted;
                lock.unlock();
                try
                {
                    for (auto const& line : batch) logger.WriteLine(line);
                    if (lost)
                        logger.WriteLine(FormatLine(LogLevel::Warn, LogCategory::App,
                            "Async log queue overflow: dropped=" + std::to_string(lost)));
                }
                catch (...) {} // 写入失败不应导致进程退出或阻塞 Flush
                batch.clear();
                lock.lock();
                completed = through;
                drained.notify_all();
            }
        }

        ~AsyncWriter()
        {
            if (!worker.joinable()) return;
            {
                std::lock_guard lock(gate);
                stopping = true;
            }
            ready.notify_one();
            worker.join();
        }
    };

    void AppLogger::Flush() const noexcept
    {
        std::unique_lock lock(m_async->gate);
        auto const target = m_async->submitted;
        m_async->drained.wait(lock, [&] { return m_async->completed >= target; });
    }

    // ------------------------------------------------------------------ 构造 / 目录

    fs::path AppLogger::DefaultLogDirectory()
    {
        std::string configOverride;
#ifdef _WIN32
        {
            char* env = nullptr;
            std::size_t len = 0;
            if (_dupenv_s(&env, &len, "MIDISPLAY_CONFIG_DIR") == 0 && env != nullptr)
            {
                configOverride = env;
                std::free(env);
            }
        }
#else
        if (char const* env = std::getenv("MIDISPLAY_CONFIG_DIR"))
        {
            configOverride = env;
        }
#endif
        if (!configOverride.empty())
        {
            return fs::path(configOverride) / "Logs";
        }

        std::string base;
#ifdef _WIN32
        char* env = nullptr;
        std::size_t len = 0;
        if (_dupenv_s(&env, &len, "LOCALAPPDATA") == 0 && env != nullptr)
        {
            base = env;
            std::free(env);
        }
#else
        if (char const* env = std::getenv("LOCALAPPDATA"))
        {
            base = env;
        }
#endif
        if (!base.empty())
        {
            return fs::path(base) / "MiDisplay" / "Logs";
        }
        std::error_code ec;
        auto tmp = fs::temp_directory_path(ec);
        if (ec) tmp = fs::path(".");
        return tmp / "MiDisplay" / "Logs";
    }

    AppLogger::AppLogger(AppLoggerOptions options)
        : m_directory(options.directory.empty() ? DefaultLogDirectory() : std::move(options.directory))
        , m_fileName(options.fileName.empty() ? std::string("midisplay.log") : std::move(options.fileName))
        , m_maxFileSizeBytes(std::max<std::uint64_t>(1, options.maxFileSizeBytes))
        , m_maxBackupCount(std::max(0, options.maxBackupCount))
        , m_mirrorToDebugger(options.mirrorToDebugger)
        , m_debugEnabled(options.debugEnabled)
        , m_async(std::make_unique<AsyncWriter>())
    {
        m_activeFile = m_directory / m_fileName;
    }

    AppLogger::~AppLogger() = default;

    AppLogger& AppLogger::Shared()
    {
        static AppLogger instance{};
        return instance;
    }

    fs::path AppLogger::BackupFile(int index) const
    {
        return m_directory / (m_fileName + "." + std::to_string(index));
    }

    // ------------------------------------------------------------------ 脱敏 / 格式化

    std::string AppLogger::Sanitize(std::string_view message)
    {
        if (message.empty()) return {};
        std::string text(message);

        bool hasToken = ToLowerAscii(text).find("token") != std::string::npos;
        bool hasAuth = text.find("AUTH") != std::string::npos;
        if (!hasToken && !hasAuth) return text;

        if (hasToken)
        {
            // 1) token=... / "bleToken":"..." / 'authToken': '...'
            text = ReplaceAll(text, KeyTokenRegex(), [](std::smatch const& m) {
                std::string value = m[2].str();
                if (AlreadyRedacted(value)) return m[0].str();
                return m[1].str() + RedactValue(value);
            });

            // 2) token_hex <hex>
            text = ReplaceAll(text, TokenHexRegex(), [](std::smatch const& m) {
                return m[1].str() + std::string(kRedacted);
            });
        }

        if (hasAuth)
        {
            // 3) AUTH <token>
            text = ReplaceAll(text, AuthRegex(), [](std::smatch const& m) {
                std::string value = m[2].str();
                if (AlreadyRedacted(value) || IsAuthStatusWord(value)) return m[0].str();
                return m[1].str() + RedactValue(value);
            });
        }

        return text;
    }

    std::string AppLogger::FormatByteSize(std::uint64_t bytes)
    {
        if (bytes == 0) return "0 KB";
        constexpr std::uint64_t oneMB = 1024ull * 1024ull;
        char buf[48]{};
        if (bytes < oneMB)
        {
            long long kb = static_cast<long long>(static_cast<double>(bytes) / 1024.0 + 0.5);
            if (kb < 1) kb = 1;
            std::snprintf(buf, sizeof(buf), "%lld KB", kb);
            return buf;
        }
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / static_cast<double>(oneMB));
        return buf;
    }

    std::string AppLogger::BuildGitCommit()
    {
        std::string sha(MIDISPLAY_GIT_SHA);
        if (sha.empty()) return "unknown";
        return sha;
    }

    std::string AppLogger::BuildStartupFingerprintHeader()
    {
        return std::string("[BUILD] MiDisplay v") + MIDISPLAY_VERSION_STR
            + " (git=" + BuildGitCommit()
            + ", arch=" + BuildArchitectureName()
            + ", os=" + QueryOsBuildDescription() + ")";
    }

    std::string AppLogger::FormatLine(LogLevel level, LogCategory category, std::string_view sanitized)
    {
        std::string flattened(sanitized);
        flattened = ReplaceAllLiteral(std::move(flattened), "\r\n", " \xE2\x8F\x8E ");
        flattened = ReplaceAllLiteral(std::move(flattened), "\r", " \xE2\x8F\x8E ");
        flattened = ReplaceAllLiteral(std::move(flattened), "\n", " \xE2\x8F\x8E ");

        std::string line = FormatTimestamp();
        line += " [";
        line += LogLevelTag(level);
        line += "] [";
        line += LogCategoryName(category);
        line += "] ";
        line += flattened;
        line += '\n';
        return line;
    }

    // ------------------------------------------------------------------ 写入

    void AppLogger::Log(LogLevel level, LogCategory category, std::string_view message)
    {
        if (level == LogLevel::Debug && !m_debugEnabled.load())
        {
            return;
        }

        // 先打上当前时间并脱敏，不保留调用方的 string_view 或密钥。
        std::string line = FormatLine(level, category, Sanitize(message));
        if (useAsyncLog) m_async->Enqueue(*this, std::move(line));
        else WriteLine(line);
    }

    void AppLogger::WriteLine(std::string const& line)
    {
#ifdef _WIN32
        if (m_mirrorToDebugger)
        {
            OutputDebugStringA(("[MiDisplay] " + line).c_str());
        }
#else
        (void)m_mirrorToDebugger; // 非 Windows 无调试器镜像
#endif

        std::lock_guard<std::mutex> lock(m_mutex);
        AppendLocked(line);
    }

    void AppLogger::Debug(std::string_view message, LogCategory category) { Log(LogLevel::Debug, category, message); }
    void AppLogger::Info(std::string_view message, LogCategory category) { Log(LogLevel::Info, category, message); }
    void AppLogger::Warn(std::string_view message, LogCategory category) { Log(LogLevel::Warn, category, message); }
    void AppLogger::Error(std::string_view message, LogCategory category) { Log(LogLevel::Error, category, message); }

    std::uint64_t AppLogger::FileSizeOrZero(fs::path const& file)
    {
        std::error_code ec;
        auto size = fs::file_size(file, ec);
        return ec ? 0 : static_cast<std::uint64_t>(size);
    }

    void AppLogger::AppendLocked(std::string const& data)
    {
        std::error_code ec;
        fs::create_directories(m_directory, ec);

        std::uint64_t current = FileSizeOrZero(m_activeFile);
        if (current > 0 && current + data.size() > m_maxFileSizeBytes)
        {
            RotateLocked();
        }

        std::ofstream out(m_activeFile, std::ios::binary | std::ios::app);
        if (!out) return; // 磁盘异常时静默降级，不阻塞主业务流程
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
    }

    void AppLogger::RotateLocked()
    {
        std::error_code ec;
        if (m_maxBackupCount == 0)
        {
            fs::remove(m_activeFile, ec);
            return;
        }

        fs::remove(BackupFile(m_maxBackupCount), ec);
        for (int index = m_maxBackupCount - 1; index >= 1; --index)
        {
            auto src = BackupFile(index);
            if (fs::exists(src, ec))
            {
                auto dst = BackupFile(index + 1);
                fs::remove(dst, ec);
                fs::rename(src, dst, ec);
            }
        }

        if (fs::exists(m_activeFile, ec))
        {
            auto first = BackupFile(1);
            fs::remove(first, ec);
            fs::rename(m_activeFile, first, ec);
        }
    }

    // ------------------------------------------------------------------ 查询 / 导出 / 清理

    fs::path AppLogger::DiagnosticSummaryFile() const
    {
        return m_directory / "diag_state.txt";
    }

    bool AppLogger::WriteRuntimeDiagnosticSummary(std::string_view summary)
    {
        std::string sanitized = SanitizeMultiline(summary);
        std::string_view const bounded = TruncateUtf8Safe(sanitized, kMaxRuntimeDiagSummaryBytes);

        std::lock_guard<std::mutex> lock(m_mutex);
        std::error_code ec;
        fs::create_directories(m_directory, ec);
        if (ec) return false;

        fs::path target = DiagnosticSummaryFile();
        fs::path tmp = m_directory / "diag_state.txt.tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) return false;
            if (!bounded.empty())
            {
                out.write(bounded.data(), static_cast<std::streamsize>(bounded.size()));
            }
            out.flush();
            if (!out)
            {
                out.close();
                fs::remove(tmp, ec);
                return false;
            }
        }

#ifdef _WIN32
        if (!MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            fs::remove(tmp, ec);
            return false;
        }
#else
        fs::rename(tmp, target, ec);
        if (ec)
        {
            fs::remove(tmp, ec);
            return false;
        }
#endif
        return true;
    }

    std::string AppLogger::ReadRuntimeDiagnosticSummary() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        fs::path target = DiagnosticSummaryFile();
        std::ifstream in(target, std::ios::binary);
        if (!in) return {};

        // 多读 1 字节用于探测文件是否超出 64KB，从而在边界处安全回退不截断多字节 UTF-8 字符
        std::string raw(kMaxRuntimeDiagSummaryBytes + 1u, '\0');
        in.read(raw.data(), static_cast<std::streamsize>(raw.size()));
        auto bytesRead = static_cast<std::size_t>(in.gcount());
        raw.resize(bytesRead);
        if (raw.empty()) return {};

        std::string_view const boundedRaw = TruncateUtf8Safe(raw, kMaxRuntimeDiagSummaryBytes);
        std::string sanitized = SanitizeMultiline(boundedRaw);
        if (sanitized.size() > kMaxRuntimeDiagSummaryBytes)
        {
            sanitized.resize(TruncateUtf8Safe(sanitized, kMaxRuntimeDiagSummaryBytes).size());
        }
        return sanitized;
    }

    std::vector<fs::path> AppLogger::LogFilesOldestFirstLocked() const
    {
        std::vector<fs::path> files;
        std::error_code ec;
        for (int index = m_maxBackupCount; index >= 1; --index)
        {
            auto candidate = BackupFile(index);
            if (fs::exists(candidate, ec)) files.push_back(std::move(candidate));
        }
        if (fs::exists(m_activeFile, ec)) files.push_back(m_activeFile);
        return files;
    }

    std::vector<fs::path> AppLogger::LogFilesOldestFirst() const
    {
        Flush();
        std::lock_guard<std::mutex> lock(m_mutex);
        return LogFilesOldestFirstLocked();
    }

    std::uint64_t AppLogger::TotalLogSizeBytes() const
    {
        Flush();
        std::lock_guard<std::mutex> lock(m_mutex);
        std::uint64_t total = 0;
        for (auto const& file : LogFilesOldestFirstLocked())
        {
            total += FileSizeOrZero(file);
        }
        return total;
    }

    std::vector<std::string> AppLogger::ReadRecentLines(std::size_t maxLines) const
    {
        std::vector<std::string> collected;
        if (maxLines == 0) return collected;

        Flush();
        std::lock_guard<std::mutex> lock(m_mutex);
        auto files = LogFilesOldestFirstLocked();
        for (auto it = files.rbegin(); it != files.rend(); ++it)
        {
            std::string content;
            if (!ReadWholeFile(*it, content)) continue;

            std::vector<std::string> lines;
            std::size_t start = 0;
            while (start < content.size())
            {
                auto nl = content.find('\n', start);
                if (nl == std::string::npos)
                {
                    lines.push_back(content.substr(start));
                    break;
                }
                lines.push_back(content.substr(start, nl - start));
                start = nl + 1;
            }
            if (lines.empty()) continue;

            collected.insert(collected.begin(), lines.begin(), lines.end());
            if (collected.size() >= maxLines)
            {
                collected.erase(collected.begin(), collected.end() - static_cast<std::ptrdiff_t>(maxLines));
                return collected;
            }
        }
        return collected;
    }

    bool AppLogger::ExportCombinedLog(fs::path const& destFile, std::string_view diagnosticHeader)
    {
        Flush();
        std::lock_guard<std::mutex> lock(m_mutex);

        std::error_code ec;
        auto parent = destFile.parent_path();
        if (!parent.empty())
        {
            fs::create_directories(parent, ec);
            if (ec) return false;
        }

        std::string combined;
        if (!diagnosticHeader.empty())
        {
            combined = Sanitize(diagnosticHeader);
            if (combined.back() != '\n') combined.push_back('\n');
        }

        for (auto const& file : LogFilesOldestFirstLocked())
        {
            std::string chunk;
            if (ReadWholeFile(file, chunk)) combined += chunk;
        }

        // 先写临时文件再替换，避免导出中断留下半截文件
        fs::path tmp = destFile;
        tmp += ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) return false;
            out.write(combined.data(), static_cast<std::streamsize>(combined.size()));
            out.flush();
            if (!out) return false;
        }
        fs::rename(tmp, destFile, ec);
        if (ec)
        {
            fs::remove(tmp, ec);
            return false;
        }
        return true;
    }

    void AppLogger::ClearLogs()
    {
        Flush();
        std::lock_guard<std::mutex> lock(m_mutex);
        std::error_code ec;
        fs::remove(m_activeFile, ec);
        for (int index = 1; index <= m_maxBackupCount; ++index)
        {
            fs::remove(BackupFile(index), ec);
        }
        fs::remove(DiagnosticSummaryFile(), ec);
        fs::remove(m_directory / "diag_state.txt.tmp", ec);
        fs::create_directories(m_directory, ec);
    }
}
