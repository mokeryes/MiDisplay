// 滚动脱敏日志 + 更新器协议层单元测试（macOS clang++ / Windows MSVC 均可编译运行）
//   clang++ -std=c++20 -Wall -Wextra windows/tests/LoggerAndUpdaterTests.cpp windows/AppLogger.cpp \
//       windows/Updater.cpp -Iwindows -o /tmp/logger_updater_tests && /tmp/logger_updater_tests

#include "../AppLogger.h"
#include "../Updater.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace fs = std::filesystem;
using namespace MiDisplay;

namespace
{
    struct TestRunner
    {
        int passed{ 0 };

        void Check(bool condition, std::string const& message)
        {
            if (!condition) throw std::runtime_error(message);
        }

        template <typename A, typename B>
        void Eq(A const& actual, B const& expected, std::string const& message)
        {
            if (!(actual == expected))
            {
                std::ostringstream os;
                os << message << " | actual=[" << actual << "] expected=[" << expected << "]";
                throw std::runtime_error(os.str());
            }
        }

        template <typename Fn>
        void Case(char const* name, Fn&& fn)
        {
            fn();
            ++passed;
            std::cout << "  [PASS] " << name << '\n';
        }
    };

    std::string ReadAll(fs::path const& file)
    {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    void WriteAll(fs::path const& file, std::string const& data)
    {
        fs::create_directories(file.parent_path());
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
    }

    bool Contains(std::string const& text, std::string_view needle)
    {
        return text.find(needle) != std::string::npos;
    }

    struct TempDir
    {
        fs::path path;
        explicit TempDir(std::string const& tag)
        {
            path = fs::temp_directory_path() / ("midisplay_lu_tests_" + tag);
            std::error_code ec;
            fs::remove_all(path, ec);
            fs::create_directories(path);
        }
        ~TempDir()
        {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    };

    // ------------------------------------------------------------------ AppLogger

    void TestSanitize(TestRunner& t)
    {
        t.Case("Sanitize: AUTH <token> 脱敏", [&] {
            t.Eq(AppLogger::Sanitize("send AUTH MonitorSwitchBLE now"), std::string("send AUTH [REDACTED] now"), "AUTH");
            t.Eq(AppLogger::Sanitize("AUTH s3cr3t-token\n"), std::string("AUTH [REDACTED]\n"), "AUTH line");
            t.Eq(AppLogger::Sanitize("AUTH \"quoted token\""), std::string("AUTH \"[REDACTED]\""), "AUTH quoted");
        });

        t.Case("Sanitize: token_hex <hex> 脱敏（含 adb 命令行）", [&] {
            t.Eq(AppLogger::Sanitize("am broadcast --es token_hex 4d6f6e69746f72537769746368424c45 --ez preserve_existing true"),
                std::string("am broadcast --es token_hex [REDACTED] --ez preserve_existing true"), "token_hex space");
            t.Eq(AppLogger::Sanitize("token_hex=4D6F6E69746F72"), std::string("token_hex=[REDACTED]"), "token_hex eq");
        });

        t.Case("Sanitize: JSON bleToken / token= / auth_token 脱敏", [&] {
            t.Eq(AppLogger::Sanitize(R"({"id":"a","bleToken":"abcdef123","name":"x"})"),
                std::string(R"({"id":"a","bleToken":"[REDACTED]","name":"x"})"), "json bleToken");
            t.Eq(AppLogger::Sanitize("connect token=abc123&foo=1"), std::string("connect token=[REDACTED]&foo=1"), "token=");
            t.Eq(AppLogger::Sanitize("cfg: auth_token: 'xyz789', ok"), std::string("cfg: auth_token: '[REDACTED]', ok"), "single quote");
            t.Eq(AppLogger::Sanitize("TOKEN = Secret99;"), std::string("TOKEN = [REDACTED];"), "case-insensitive");
        });

        t.Case("Sanitize: 幂等且不误伤普通错误文本 / IP / 设备短 ID", [&] {
            auto once = AppLogger::Sanitize("AUTH abc token=xyz bleToken\":\"q\"");
            t.Eq(AppLogger::Sanitize(once), once, "idempotent");

            for (std::string_view plain : {
                     "AUTH failed: unauthorized",
                     "AUTH ok",
                     "AUTH_OK received",
                     "BLE write failed, error 0x80070005",
                     "connected to 192.168.1.23:5555 id=7e3a0001",
                     "device short id AB12CD34 reconnecting",
                     "token_hex missing in intent",
                     "tokens refreshed: 3",
                     "authorization header absent",
                     "" })
            {
                t.Eq(AppLogger::Sanitize(plain), std::string(plain), std::string("plain text untouched: ") + std::string(plain));
            }
        });
    }

    void TestLoggerBasics(TestRunner& t)
    {
        t.Case("FormatByteSize: 0 / KB / MB 格式", [&] {
            t.Eq(AppLogger::FormatByteSize(0), std::string("0 KB"), "0");
            t.Eq(AppLogger::FormatByteSize(1), std::string("1 KB"), "1 byte -> 1 KB");
            t.Eq(AppLogger::FormatByteSize(1536), std::string("2 KB"), "1.5 KB rounds up");
            t.Eq(AppLogger::FormatByteSize(1024 * 1024 - 1), std::string("1024 KB"), "just under 1 MB");
            t.Eq(AppLogger::FormatByteSize(1024 * 1024), std::string("1.0 MB"), "1 MB");
            t.Eq(AppLogger::FormatByteSize(10ull * 1024 * 1024), std::string("10.0 MB"), "10 MB");
            t.Eq(AppLogger::kDefaultMaxFileSizeBytes, 2ull * 1024 * 1024, "2MB per file");
            t.Eq(AppLogger::kDefaultMaxBackupCount, 4, "4 backups");
            t.Eq(AppLogger::kDefaultMaxTotalSizeBytes, 10ull * 1024 * 1024, "10MB total");
        });

        t.Case("默认级别过滤：Debug 被忽略，开启后全量记录", [&] {
            TempDir tmp("levels");
            AppLoggerOptions opts;
            opts.directory = tmp.path / "Logs";
            AppLogger logger(opts);
            t.Check(!logger.IsDebugEnabled(), "debug off by default");

            logger.Debug("dbg-1");
            logger.Info("info-1", LogCategory::Ble);
            logger.Warn("warn-1", LogCategory::Topology);
            logger.Error("err-1", LogCategory::Updater);
            auto text = ReadAll(logger.ActiveLogFile());
            t.Check(!Contains(text, "dbg-1"), "debug ignored");
            t.Check(Contains(text, "[INFO] [BLE] info-1"), "info line");
            t.Check(Contains(text, "[WARN] [Topology] warn-1"), "warn line");
            t.Check(Contains(text, "[ERROR] [Updater] err-1"), "error line");

            logger.SetDebugEnabled(true);
            logger.Debug("dbg-2", LogCategory::Hotkey);
            text = ReadAll(logger.ActiveLogFile());
            t.Check(Contains(text, "[DEBUG] [Hotkey] dbg-2"), "debug recorded when enabled");
            t.Eq(logger.LogFilesOldestFirst().size(), std::size_t(1), "single file");
        });

        t.Case("写入前自动脱敏并把多行压平为单行", [&] {
            TempDir tmp("sanitize_write");
            AppLoggerOptions opts;
            opts.directory = tmp.path;
            AppLogger logger(opts);
            logger.Info("pair AUTH MySecretToken ok\nsecond line\r\nthird", LogCategory::Ble);
            logger.Info(R"({"bleToken":"topsecret"})", LogCategory::Ble);
            auto text = ReadAll(logger.ActiveLogFile());
            t.Check(!Contains(text, "MySecretToken"), "AUTH token not leaked");
            t.Check(!Contains(text, "topsecret"), "json token not leaked");
            t.Check(Contains(text, "[REDACTED]"), "redacted marker");
            t.Check(Contains(text, "second line \xE2\x8F\x8E third"), "CRLF flattened");
            // 两条日志 = 恰好两行
            std::size_t lines = 0;
            for (char c : text) if (c == '\n') ++lines;
            t.Eq(lines, std::size_t(2), "exactly 2 lines");
            t.Check(text.size() > 23 && text[4] == '-' && text[7] == '-' && text[10] == ' ' && text[13] == ':' && text[19] == '.',
                "timestamp yyyy-MM-dd HH:mm:ss.SSS");
        });

        t.Case("默认日志目录：%LOCALAPPDATA%/MiDisplay/Logs", [&] {
            TempDir tmp("default_dir");
#ifdef _WIN32
            _putenv_s("LOCALAPPDATA", tmp.path.string().c_str());
#else
            setenv("LOCALAPPDATA", tmp.path.string().c_str(), 1);
#endif
            auto dir = AppLogger::DefaultLogDirectory();
            t.Check(dir == tmp.path / "MiDisplay" / "Logs", "LOCALAPPDATA based default");
            AppLogger logger;
            t.Check(logger.ActiveLogFile() == tmp.path / "MiDisplay" / "Logs" / "midisplay.log", "default file name");
            t.Eq(LogLevelTag(LogLevel::Warn), std::string_view("WARN"), "tag");
            t.Eq(LogCategoryName(LogCategory::Adb), std::string_view("ADB"), "category");
            t.Eq(LogCategoryName(LogCategory::Peer), std::string_view("Peer"), "peer category");
        });

        t.Case("BuildStartupFingerprintHeader：输出版本 + git + arch + os 指纹头", [&] {
            auto header = AppLogger::BuildStartupFingerprintHeader();
            t.Check(header.rfind("[BUILD] MiDisplay v", 0) == 0, "starts with [BUILD] MiDisplay v: " + header);
            t.Check(Contains(header, "git="), "contains git=: " + header);
            t.Check(Contains(header, "arch="), "contains arch=: " + header);
            t.Check(Contains(header, "os="), "contains os=: " + header);
            t.Check(!AppLogger::BuildGitCommit().empty(), "git commit non-empty");
        });
    }

    void TestAsyncLogger(TestRunner& t)
    {
        t.Case("控制线程日志：异步排空、顺序、脱敏、级别和作用域恢复", [&] {
            TempDir tmp("async_control");
            AppLoggerOptions opts;
            opts.directory = tmp.path;
            opts.mirrorToDebugger = false;
            AppLogger logger(opts);
            {
                AppLogger::ScopedAsyncLog const control(true);
                logger.Debug("filtered");
                logger.Info("AUTH secret\nnext", LogCategory::Peer);
                {
                    AppLogger::ScopedAsyncLog const nested(true);
                    logger.Warn("input 42", LogCategory::Input);
                }
                logger.SetDebugEnabled(true);
                logger.Debug("last", LogCategory::Input);
                logger.SetDebugEnabled(false);
            }
            logger.Flush();
            auto text = ReadAll(logger.ActiveLogFile());
            t.Check(!Contains(text, "secret") && !Contains(text, "filtered"), "redaction and level at submission");
            auto lines = logger.ReadRecentLines();
            t.Eq(lines.size(), std::size_t(3), "exactly three lines after drain");
            t.Check(Contains(lines[0], "[INFO] [Peer] AUTH [REDACTED]") && Contains(lines[0], "next"), "redacted line");
            t.Check(Contains(lines[1], "[WARN] [Input] input 42"), "second warning");
            t.Check(Contains(lines[2], "[DEBUG] [Input] last"), "third debug");
            logger.Info("sync after scope");
            t.Check(Contains(ReadAll(logger.ActiveLogFile()), "sync after scope"), "caller returns to synchronous mode");
        });

        t.Case("异步日志：超限丢弃有计数，导出、清理和析构排空队列", [&] {
            TempDir tmp("async_drain");
            AppLoggerOptions opts;
            opts.directory = tmp.path;
            opts.mirrorToDebugger = false;
            auto const combined = tmp.path / "all.txt";
            {
                AppLogger logger(opts);
                AppLogger::ScopedAsyncLog const control(true);
                logger.Info(std::string(600 * 1024, 'x'));
                logger.Warn("before export");
                t.Check(logger.ExportCombinedLog(combined, ""), "export");
                auto text = ReadAll(combined);
                t.Check(Contains(text, "overflow: dropped=1") && !Contains(text, "xxxx"), "bounded queue");
                t.Check(Contains(text, "before export"), "export sees queued lines");
                logger.Info("before clear");
                logger.ClearLogs();
                t.Eq(logger.TotalLogSizeBytes(), std::uint64_t(0), "clear drains prior lines");
                logger.Info("last before destruction");
            }
            auto text = ReadAll(tmp.path / opts.fileName);
            t.Check(!Contains(text, "before clear") && Contains(text, "last before destruction"), "destructor drained");
        });

        t.Case("异步日志：多生产者与同步诊断摘要并发", [&] {
            TempDir tmp("async_concurrent");
            AppLoggerOptions opts;
            opts.directory = tmp.path;
            opts.mirrorToDebugger = false;
            AppLogger logger(opts);
            auto produce = [&](std::string const& prefix) {
                AppLogger::ScopedAsyncLog const control(true);
                for (int i = 0; i < 40; ++i) logger.Info(prefix + std::to_string(i));
            };
            std::thread a(produce, "control-");
            std::thread b(produce, "inject-");
            bool const written = logger.WriteRuntimeDiagnosticSummary("test summary");
            a.join();
            b.join();
            t.Check(written && logger.ReadRuntimeDiagnosticSummary() == "test summary", "summary intact");
            t.Eq(logger.ReadRecentLines().size(), std::size_t(80), "all lines visible to diagnostics");
        });
    }

    void TestRotationAndExport(TestRunner& t)
    {
        t.Case("真实文件轮转：单文件上限 + 最多 4 个备份 + 最老被淘汰", [&] {
            TempDir tmp("rotate");
            AppLoggerOptions opts;
            opts.directory = tmp.path;
            opts.maxFileSizeBytes = 400;
            opts.maxBackupCount = 4;
            AppLogger logger(opts);

            for (int i = 0; i < 60; ++i)
            {
                logger.Info("rotation-payload-line-" + std::to_string(1000 + i) + "-xxxxxxxxxxxxxxxxxxxxxxxx");
            }

            auto files = logger.LogFilesOldestFirst();
            t.Eq(files.size(), std::size_t(5), "active + 4 backups");
            t.Check(files.front().filename() == "midisplay.log.4", "oldest is .4");
            t.Check(files.back().filename() == "midisplay.log", "newest is active");
            t.Check(!fs::exists(tmp.path / "midisplay.log.5"), "no .5 backup");

            for (auto const& f : files)
            {
                t.Check(fs::file_size(f) <= 400, "each file <= limit: " + f.filename().string());
            }
            t.Check(logger.TotalLogSizeBytes() <= 400ull * 5, "total <= (backups+1)*limit");
            t.Check(logger.TotalLogSizeBytes() > 0, "total > 0");

            // 最新一条在 active 文件，最老留存的内容必须早于较新文件
            auto all = logger.ReadRecentLines(1000);
            t.Check(!all.empty(), "has lines");
            t.Check(Contains(all.back(), "rotation-payload-line-1059"), "last line is newest");
            t.Check(!Contains(ReadAll(tmp.path / "midisplay.log.4"), "line-1000-"), "oldest lines evicted");

            // 顺序必须严格递增（旧 -> 新）
            int prev = -1;
            for (auto const& line : all)
            {
                auto pos = line.find("line-");
                t.Check(pos != std::string::npos, "line marker");
                int n = std::stoi(line.substr(pos + 5, 4));
                t.Check(n > prev, "monotonic order across rotated files");
                prev = n;
            }

            auto recent = logger.ReadRecentLines(3);
            t.Eq(recent.size(), std::size_t(3), "recent 3");
            t.Check(Contains(recent[2], "1059") && Contains(recent[0], "1057"), "recent window");
        });

        t.Case("maxBackupCount=0：超限直接清空当前文件，不产生备份", [&] {
            TempDir tmp("rotate0");
            AppLoggerOptions opts;
            opts.directory = tmp.path;
            opts.maxFileSizeBytes = 200;
            opts.maxBackupCount = 0;
            AppLogger logger(opts);
            for (int i = 0; i < 20; ++i) logger.Info("zero-backup-payload-" + std::to_string(i) + "-yyyyyyyyyyyyyyyy");
            t.Eq(logger.LogFilesOldestFirst().size(), std::size_t(1), "only active");
            t.Check(fs::file_size(logger.ActiveLogFile()) <= 200, "bounded");
        });

        t.Case("ExportCombinedLog：从旧到新合并 + 诊断头部（脱敏）+ 父目录自动创建", [&] {
            TempDir tmp("export");
            AppLoggerOptions opts;
            opts.directory = tmp.path / "Logs";
            opts.maxFileSizeBytes = 300;
            opts.maxBackupCount = 2;
            AppLogger logger(opts);
            for (int i = 0; i < 12; ++i) logger.Info("export-line-" + std::to_string(100 + i) + "-zzzzzzzzzzzzzzzzzzzz");

            auto dest = tmp.path / "nested" / "out" / "diag.log";
            std::string header = "MiDisplay Diagnostics\nOS: Windows 11 10.0.22631\nTopology: 2 monitors\nBLE: connected token=hunter2";
            t.Check(logger.ExportCombinedLog(dest, header), "export ok");
            auto text = ReadAll(dest);

            t.Check(text.rfind("MiDisplay Diagnostics\nOS: Windows 11", 0) == 0, "header first");
            t.Check(Contains(text, "Topology: 2 monitors\n"), "header topology line + newline");
            t.Check(!Contains(text, "hunter2"), "header sanitized");
            t.Check(Contains(text, "token=[REDACTED]"), "header redaction marker");
            t.Check(!fs::exists(fs::path(dest.string() + ".tmp")), "no temp left behind");

            // 合并内容 = 头部 + (.2 + .1 + active)
            std::string expectedBody;
            for (auto const& f : logger.LogFilesOldestFirst()) expectedBody += ReadAll(f);
            t.Check(text.size() > expectedBody.size() && text.substr(text.size() - expectedBody.size()) == expectedBody,
                "body equals oldest->newest concatenation");

            auto last = text.rfind("export-line-");
            t.Check(text.compare(last, 15, "export-line-111") == 0, "newest line is last");

            // 无头部也可导出；覆盖已有文件
            t.Check(logger.ExportCombinedLog(dest, ""), "export without header");
            t.Eq(ReadAll(dest), expectedBody, "no header -> pure body");
        });

        t.Case("ClearLogs：删除当前日志与全部备份，目录仍保留可继续写入", [&] {
            TempDir tmp("clear");
            AppLoggerOptions opts;
            opts.directory = tmp.path / "L";
            opts.maxFileSizeBytes = 250;
            opts.maxBackupCount = 3;
            AppLogger logger(opts);
            for (int i = 0; i < 30; ++i) logger.Warn("clear-me-" + std::to_string(i) + "-qqqqqqqqqqqqqqqq");
            t.Check(logger.TotalLogSizeBytes() > 0, "has data");
            t.Check(logger.LogFilesOldestFirst().size() > 1, "has backups");

            logger.ClearLogs();
            t.Eq(logger.TotalLogSizeBytes(), std::uint64_t(0), "total 0 after clear");
            t.Eq(logger.LogFilesOldestFirst().size(), std::size_t(0), "no files");
            t.Check(fs::is_directory(logger.LogDirectory()), "dir kept");
            t.Eq(AppLogger::FormatByteSize(logger.TotalLogSizeBytes()), std::string("0 KB"), "0 KB");

            logger.Info("after-clear");
            t.Eq(logger.LogFilesOldestFirst().size(), std::size_t(1), "writable again");
        });

        t.Case("RuntimeDiagnosticSummary：多行换行保留、逐行脱敏、原子覆盖、64KB上限与 ClearLogs 清理", [&] {
            TempDir tmp("diag_summary");
            AppLoggerOptions opts;
            opts.directory = tmp.path / "Logs";
            AppLogger logger(opts);

            t.Eq(logger.DiagnosticSummaryFile(), opts.directory / "diag_state.txt", "diag_state.txt path");
            t.Eq(logger.ReadRuntimeDiagnosticSummary(), std::string(""), "missing file -> empty string");

            // 写入多行内容含多种敏感密钥与 CRLF，验证换行保留（不压扁）且密钥脱敏
            std::string first =
                "Host: WinPC (877EEAAF)\r\n"
                "BLE: AUTH secret-pass-01\r\n"
                "Config: {\"bleToken\":\"tok-json-99\", \"token\": \"raw-tok\"}\n"
                "ADB: token_hex deadbeef01234567\n"
                "Displays: 2 active";
            t.Check(logger.WriteRuntimeDiagnosticSummary(first), "write summary ok");
            t.Check(fs::exists(logger.DiagnosticSummaryFile()), "diag_state.txt exists");
            t.Check(!fs::exists(opts.directory / "diag_state.txt.tmp"), "no tmp left behind");

            std::string onDisk = ReadAll(logger.DiagnosticSummaryFile());
            t.Check(!Contains(onDisk, "secret-pass-01"), "AUTH secret redacted on disk");
            t.Check(!Contains(onDisk, "tok-json-99"), "bleToken redacted on disk");
            t.Check(!Contains(onDisk, "raw-tok"), "token redacted on disk");
            t.Check(!Contains(onDisk, "deadbeef01234567"), "token_hex redacted on disk");
            t.Check(!Contains(onDisk, "\r"), "CRLF normalized to LF");
            t.Check(!Contains(onDisk, "\xE2\x8F\x8E"), "newlines NOT flattened");

            std::string readBack = logger.ReadRuntimeDiagnosticSummary();
            t.Eq(readBack, onDisk, "read back matches sanitized disk content");
            t.Check(Contains(readBack, "Host: WinPC (877EEAAF)\nBLE: AUTH [REDACTED]\n"), "multiline structure preserved");
            t.Check(Contains(readBack, "Displays: 2 active"), "last line preserved");

            // 原子覆盖更新
            t.Check(logger.WriteRuntimeDiagnosticSummary("Line1\nLine2\n"), "atomic overwrite ok");
            t.Eq(logger.ReadRuntimeDiagnosticSummary(), std::string("Line1\nLine2\n"), "overwritten content");
            t.Check(!fs::exists(opts.directory / "diag_state.txt.tmp"), "no tmp left after overwrite");

            // 即便磁盘文件被外部写入了未脱敏敏感信息或超过 64KB，读取时也会截断并脱敏
            std::string huge(70 * 1024, 'A');
            huge.replace(0, 22, "token=leak_from_disk\n");
            WriteAll(logger.DiagnosticSummaryFile(), huge);
            std::string safeRead = logger.ReadRuntimeDiagnosticSummary();
            t.Check(!Contains(safeRead, "leak_from_disk"), "read path also sanitizes");
            t.Check(Contains(safeRead, "token=[REDACTED]\n"), "read path redacts token");
            t.Check(safeRead.size() <= 64u * 1024u, "read bounded by strict 64KB cap");

            // UTF-8 多字节 64KB 安全截断：写入侧与读取侧均不得从 2/3/4 字节字符中间截断
            auto isValidUtf8 = [](std::string_view s) -> bool {
                std::size_t i = 0;
                while (i < s.size())
                {
                    unsigned char c = static_cast<unsigned char>(s[i]);
                    std::size_t seqLen = 0;
                    if ((c & 0x80u) == 0x00u) seqLen = 1;
                    else if ((c & 0xE0u) == 0xC0u) seqLen = 2;
                    else if ((c & 0xF0u) == 0xE0u) seqLen = 3;
                    else if ((c & 0xF8u) == 0xF0u) seqLen = 4;
                    else return false;
                    if (i + seqLen > s.size()) return false;
                    for (std::size_t k = 1; k < seqLen; ++k)
                    {
                        if ((static_cast<unsigned char>(s[i + k]) & 0xC0u) != 0x80u) return false;
                    }
                    i += seqLen;
                }
                return true;
            };

            // 覆盖 2/3/4 字节多字节字符在 64KB 边界的所有对齐偏移
            std::string const utf8Samples[] = {
                "\xC3\xA9",         // 2B: é
                "\xE4\xB8\xAD",     // 3B: 中
                "\xF0\x9F\x98\x80", // 4B: 😀
            };
            for (auto const& ch : utf8Samples)
            {
                for (std::size_t pad = 0; pad < ch.size(); ++pad)
                {
                    std::string payload(pad, 'X');
                    while (payload.size() < 68u * 1024u)
                    {
                        payload += ch;
                    }
                    // 1) WriteRuntimeDiagnosticSummary 写入侧安全截断
                    t.Check(logger.WriteRuntimeDiagnosticSummary(payload), "write huge utf8 ok");
                    std::string writtenDisk = ReadAll(logger.DiagnosticSummaryFile());
                    t.Check(writtenDisk.size() <= 64u * 1024u, "written utf8 <= 64KB");
                    t.Check(writtenDisk.size() > 64u * 1024u - ch.size(), "written utf8 keeps max complete chars");
                    t.Check(isValidUtf8(writtenDisk), "written utf8 has no split multibyte char");

                    // 2) ReadRuntimeDiagnosticSummary 读取侧安全截断（外部直接写入 >64KB 原文）
                    WriteAll(logger.DiagnosticSummaryFile(), payload);
                    std::string readUtf8 = logger.ReadRuntimeDiagnosticSummary();
                    t.Check(readUtf8.size() <= 64u * 1024u, "read utf8 <= 64KB");
                    t.Check(readUtf8.size() > 64u * 1024u - ch.size(), "read utf8 keeps max complete chars");
                    t.Check(isValidUtf8(readUtf8), "read utf8 has no split multibyte char");
                }
            }

            // ClearLogs 同步清理 diag_state.txt
            logger.ClearLogs();
            t.Check(!fs::exists(logger.DiagnosticSummaryFile()), "ClearLogs removes diag_state.txt");
            t.Eq(logger.ReadRuntimeDiagnosticSummary(), std::string(""), "empty after ClearLogs");
        });
    }

    // ------------------------------------------------------------------ Updater

    void TestSemVer(TestRunner& t)
    {
        using namespace Updater;

        t.Case("SemVer 解析：纯净 / v / windows-v / macos-v / 预发布 / 构建元数据", [&] {
            auto a = ParseSemVer("2.5.2");
            t.Check(a && a->major == 2 && a->minor == 5 && a->patch == 2 && !a->IsPrerelease(), "plain");
            t.Check(ParseSemVer("v2.5.2") == a, "v prefix");
            t.Check(ParseSemVer("V2.5.2") == a, "V prefix");
            t.Check(ParseSemVer("windows-v2.5.2") == a, "windows-v prefix");
            t.Check(ParseSemVer("  2.5.2\n") == a, "trim");
            t.Check(ParseSemVer("2.5.2+build.7") == a, "build metadata ignored");
            auto d = ParseSemVer("2.5.2-dev.18");
            t.Check(d && d->IsPrerelease() && d->prerelease == "dev.18" && d->ToString() == "2.5.2-dev.18", "prerelease");

            for (auto bad : { "", "v", "2.5", "2.5.2.1", "2.x.2", "a.b.c", "2.5.2-", "2.5.2-a..b", "-1.0.0", "2..2", "1.2.3 4" })
            {
                t.Check(!ParseSemVer(bad).has_value(), std::string("reject: ") + bad);
            }
        });

        t.Case("SemVer 比较：数字序 / 正式版 > 同号预发布 / 预发布标识符规则", [&] {
            auto V = [](char const* s) { return *ParseSemVer(s); };
            t.Check(V("2.5.2") > V("2.5.1"), "patch");
            t.Check(V("2.10.0") > V("2.9.9"), "numeric not lexical");
            t.Check(V("3.0.0") > V("2.99.99"), "major");
            t.Check(V("2.5.2") == V("v2.5.2"), "eq across prefix");
            t.Check(V("2.5.2") > V("2.5.2-dev.18"), "release > prerelease");
            t.Check(V("2.5.2-dev.18") < V("2.5.2"), "prerelease < release");
            t.Check(V("2.5.2-dev.18") > V("2.5.2-dev.9"), "dev.18 > dev.9 numerically");
            t.Check(V("2.5.2-dev.1") < V("2.5.2-dev.1.1"), "longer set larger");
            t.Check(V("2.5.2-alpha") < V("2.5.2-beta"), "alpha < beta");
            t.Check(V("2.5.2-1") < V("2.5.2-alpha"), "numeric id < alpha id");
            t.Check(V("2.5.3-dev.1") > V("2.5.2"), "higher core wins over lower release");
            t.Check(V("2.5.2-dev.18") <= V("2.5.2-dev.18") && V("2.5.2-dev.18") >= V("2.5.2-dev.18"), "reflexive");
            t.Check(V("2.5.2-dev.18") != V("2.5.2-dev.19"), "ne");
        });

        t.Case("发布标签过滤：接纳 v* / windows-v*，忽略 macos-v* 与其他标签", [&] {
            t.Check(ParseWindowsReleaseTag("v2.5.2").has_value(), "v tag");
            t.Check(ParseWindowsReleaseTag("windows-v2.5.2").has_value(), "windows-v tag");
            t.Check(ParseWindowsReleaseTag("Windows-V2.5.2").has_value(), "case-insensitive windows-v");
            t.Check(!ParseWindowsReleaseTag("macos-v2.5.2").has_value(), "macos-v ignored");
            t.Check(!ParseWindowsReleaseTag("android-v1.0.0").has_value(), "android ignored");
            t.Check(!ParseWindowsReleaseTag("2.5.2").has_value(), "bare version not a tag");
            t.Check(!ParseWindowsReleaseTag("vv2.5.2").has_value(), "double v rejected");
            t.Check(!ParseWindowsReleaseTag("windows-v").has_value(), "empty rejected");
            auto pre = ParseWindowsReleaseTag("v2.5.2-dev.18");
            t.Check(pre && pre->IsPrerelease(), "prerelease tag parsed (filtered at release level)");
        });
    }

    std::string Asset(std::string const& name, std::string const& url, long size = 0)
    {
        return std::string("{\"name\":\"") + name + "\",\"size\":" + std::to_string(size) +
            ",\"browser_download_url\":\"" + url + "\",\"uploader\":{\"login\":\"bot\",\"id\":123456789012}}";
    }

    std::string Release(std::string const& tag, std::string const& assetsJson, bool draft = false, bool prerelease = false,
        std::string const& body = "notes")
    {
        return std::string("{\"tag_name\":\"") + tag + "\",\"html_url\":\"https://github.com/mokeryes/MiDisplay/releases/tag/" + tag +
            "\",\"draft\":" + (draft ? "true" : "false") + ",\"prerelease\":" + (prerelease ? "true" : "false") +
            ",\"body\":\"" + body + "\",\"assets\":[" + assetsJson + "]}";
    }

    constexpr char kBase[] = "https://github.com/mokeryes/MiDisplay/releases/download/";

    void TestReleaseParsing(TestRunner& t)
    {
        using namespace Updater;
        auto cur = [](char const* v) { return *ParseSemVer(v); };

        auto winAssets = [](std::string const& ver, bool withSums = true, bool genericSums = false) {
            std::string tag = "windows-v" + ver;
            std::string a = Asset("MiDisplay-" + ver + "-Windows-x64-Setup.exe", kBase + tag + "/MiDisplay-" + ver + "-Windows-x64-Setup.exe", 15728640);
            if (withSums)
                a += "," + Asset("MiDisplay-" + ver + "-Windows-x64-SHA256SUMS.txt", kBase + tag + "/MiDisplay-" + ver + "-Windows-x64-SHA256SUMS.txt", 120);
            if (genericSums)
                a += "," + Asset("SHA256SUMS.txt", kBase + tag + "/SHA256SUMS.txt", 200);
            return a;
        };

        t.Case("GitHub JSON：匹配 Setup.exe / SHA256SUMS / 大小 / 发布说明 / html_url", [&] {
            auto json = "[" + Release("windows-v2.6.0", winAssets("2.6.0"), false, false, "Fix\\nImprove") + "]";
            auto r = ParseLatestReleaseJson(json, cur("2.5.2"));
            t.Check(r.status == UpdateStatus::Available, "available");
            t.Eq(r.currentVersion, std::string("2.5.2"), "current echoed");
            t.Eq(r.release.version.ToString(), std::string("2.6.0"), "version");
            t.Eq(r.release.tagName, std::string("windows-v2.6.0"), "tag");
            t.Eq(r.release.installerName, std::string("MiDisplay-2.6.0-Windows-x64-Setup.exe"), "installer name");
            t.Check(r.release.installerUrl == std::string(kBase) + "windows-v2.6.0/MiDisplay-2.6.0-Windows-x64-Setup.exe", "installer url");
            t.Eq(r.release.installerSize, std::uint64_t(15728640), "size");
            t.Eq(r.release.checksumName, std::string("MiDisplay-2.6.0-Windows-x64-SHA256SUMS.txt"), "sums name");
            t.Check(Contains(r.release.checksumUrl, "SHA256SUMS.txt"), "sums url");
            t.Eq(r.release.releaseNotes, std::string("Fix\nImprove"), "notes unescaped");
            t.Eq(r.release.releasePageUrl, std::string("https://github.com/mokeryes/MiDisplay/releases/tag/windows-v2.6.0"), "html_url");
        });

        t.Case("GitHub JSON：通用 v* 标签 + 通用 SHA256SUMS.txt 回退；专属校验和优先", [&] {
            auto json = "[" + Release("v2.6.0", winAssets("2.6.0", false, true)) + "]";
            auto r = ParseLatestReleaseJson(json, cur("2.5.2"));
            t.Check(r.status == UpdateStatus::Available, "v tag accepted");
            t.Eq(r.release.checksumName, std::string("SHA256SUMS.txt"), "generic sums fallback");

            auto both = "[" + Release("v2.6.0", winAssets("2.6.0", true, true)) + "]";
            auto r2 = ParseLatestReleaseJson(both, cur("2.5.2"));
            t.Eq(r2.release.checksumName, std::string("MiDisplay-2.6.0-Windows-x64-SHA256SUMS.txt"), "specific sums wins");

            // 校验和资产排在安装包之前也应正确选取专属校验和
            std::string reordered = Asset("SHA256SUMS.txt", "https://x/SHA256SUMS.txt") + "," +
                Asset("MiDisplay-2.6.0-Windows-x64-SHA256SUMS.txt", "https://x/specific.txt") + "," +
                Asset("MiDisplay-2.6.0-Windows-x64-Setup.exe", "https://x/setup.exe");
            auto r3 = ParseLatestReleaseJson("[" + Release("v2.6.0", reordered) + "]", cur("2.5.2"));
            t.Eq(r3.release.checksumUrl, std::string("https://x/specific.txt"), "specific beats earlier generic");

            auto none = "[" + Release("v2.6.0", winAssets("2.6.0", false, false)) + "]";
            auto r4 = ParseLatestReleaseJson(none, cur("2.5.2"));
            t.Check(r4.status == UpdateStatus::Available && r4.release.checksumUrl.empty(), "no sums -> empty url");
        });

        t.Case("GitHub JSON：跳过 draft / prerelease / macos-v* / 预发布标签 / 无 Windows 安装包", [&] {
            std::string items =
                Release("windows-v9.0.0", winAssets("9.0.0"), true, false) + "," +                 // draft
                Release("windows-v8.0.0", winAssets("8.0.0"), false, true) + "," +                 // prerelease
                Release("macos-v7.0.0", winAssets("7.0.0")) + "," +                                // 非 Windows 标签
                Release("windows-v6.0.0-dev.1", winAssets("6.0.0")) + "," +                        // 预发布标签
                Release("v5.0.0", Asset("MiDisplay-5.0.0-macOS.zip", "https://x/mac.zip")) + "," +  // 无 Windows 资产
                Release("windows-v2.6.1", winAssets("2.6.1"));
            auto r = ParseLatestReleaseJson("[" + items + "]", cur("2.5.2"));
            t.Check(r.status == UpdateStatus::Available, "available");
            t.Eq(r.release.version.ToString(), std::string("2.6.1"), "only valid release chosen");

            std::string onlyBad =
                Release("windows-v9.0.0", winAssets("9.0.0"), true, false) + "," +
                Release("macos-v7.0.0", winAssets("7.0.0"));
            auto r2 = ParseLatestReleaseJson("[" + onlyBad + "]", cur("2.5.2"));
            t.Check(r2.status == UpdateStatus::UpToDate, "nothing eligible -> up to date");
        });

        t.Case("GitHub JSON：取最高版本（与数组顺序无关）与同版本不重复推荐", [&] {
            std::string items = Release("windows-v2.6.0", winAssets("2.6.0")) + "," + Release("v2.7.1", winAssets("2.7.1")) + "," +
                Release("windows-v2.6.5", winAssets("2.6.5"));
            auto r = ParseLatestReleaseJson("[" + items + "]", cur("2.5.2"));
            t.Eq(r.release.version.ToString(), std::string("2.7.1"), "highest");

            auto same = ParseLatestReleaseJson("[" + items + "]", cur("2.7.1"));
            t.Check(same.status == UpdateStatus::UpToDate, "equal -> up to date");
            auto newer = ParseLatestReleaseJson("[" + items + "]", cur("3.0.0"));
            t.Check(newer.status == UpdateStatus::UpToDate, "current newer -> up to date");
        });

        t.Case("GitHub JSON：预发布当前版本升级到同号正式版；单个 release 对象", [&] {
            auto json = "[" + Release("windows-v2.5.2", winAssets("2.5.2")) + "]";
            auto r = ParseLatestReleaseJson(json, cur("2.5.2-dev.18"));
            t.Check(r.status == UpdateStatus::Available, "dev.18 -> 2.5.2 release");
            t.Eq(r.currentVersion, std::string("2.5.2-dev.18"), "current text");

            auto same = ParseLatestReleaseJson(json, cur("2.5.2"));
            t.Check(same.status == UpdateStatus::UpToDate, "release == current");

            auto single = ParseLatestReleaseJson(Release("windows-v3.0.0", winAssets("3.0.0")), cur("2.5.2"));
            t.Check(single.status == UpdateStatus::Available && single.release.version.major == 3, "object body");
        });

        t.Case("GitHub JSON：资产名匹配大小写不敏感；非规范名称不匹配；无效 JSON", [&] {
            t.Check(IsWindowsInstallerAssetName("MiDisplay-2.6.0-Windows-x64-Setup.exe"), "canonical");
            t.Check(IsWindowsInstallerAssetName("midisplay-2.6.0-windows-x64-setup.EXE"), "case-insensitive");
            t.Check(!IsWindowsInstallerAssetName("MiDisplay-Windows-x64-Setup.exe"), "missing version part");
            t.Check(!IsWindowsInstallerAssetName("MiDisplay-2.6.0-Windows-arm64-Setup.exe"), "arm64 not matched");
            t.Check(!IsWindowsInstallerAssetName("MiDisplay-2.6.0-macOS.zip"), "mac zip");
            t.Check(!IsWindowsInstallerAssetName("MiDisplay-2.6.0-Windows-x64-Portable.zip"), "portable");
            t.Check(IsWindowsChecksumAssetName("MiDisplay-2.6.0-Windows-x64-SHA256SUMS.txt"), "sums canonical");
            t.Check(!IsWindowsChecksumAssetName("SHA256SUMS.txt"), "generic handled separately");

            for (std::string_view bad : { "", "not json", "{", "[1,2,", "\"str\"", "42", "[}" })
            {
                auto r = ParseLatestReleaseJson(bad, cur("2.5.2"));
                t.Check(r.status == UpdateStatus::InvalidJson, std::string("invalid json: ") + std::string(bad));
            }
            auto empty = ParseLatestReleaseJson("[]", cur("2.5.2"));
            t.Check(empty.status == UpdateStatus::UpToDate, "empty array");
        });
    }

    void TestSha256(TestRunner& t)
    {
        using namespace Updater;

        t.Case("SHA-256 官方向量（空串 / abc / 长文本 / 百万个 a / 跨块边界）", [&] {
            t.Eq(Sha256Hex(""), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "empty");
            t.Eq(Sha256Hex("abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "abc");
            t.Eq(Sha256Hex("The quick brown fox jumps over the lazy dog"),
                std::string("d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592"), "fox");
            t.Eq(Sha256Hex(std::string(1000000, 'a')),
                std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"), "million a");
            t.Eq(Sha256Hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
                std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"), "two-block vector");
        });

        t.Case("ExtractExpectedSha256：标准 sha256sum 文本、二进制标记、路径前缀、CRLF、注释", [&] {
            std::string h1(64, 'a'), h2 = "0123456789ABCDEF0123456789abcdef0123456789ABCDEF0123456789abcdef", h3(64, '3');
            std::string sums = "# generated by sha256sum\r\n" +
                h1 + "  MiDisplay-2.6.0-Windows-x64-Setup.exe\r\n" +
                h2 + " *MiDisplay-2.6.0-Windows-x64-Portable.zip\n" +
                "\n" +
                h3 + "  ./dist/MiDisplay-2.6.0-macOS.zip\n" +
                "not-a-hash  broken-line.txt\n" +
                std::string(63, 'b') + "  short-hash.exe\n";

            auto got = ExtractExpectedSha256(sums, "MiDisplay-2.6.0-Windows-x64-Setup.exe");
            t.Check(got && *got == h1, "exe hash");
            auto portable = ExtractExpectedSha256(sums, "MiDisplay-2.6.0-Windows-x64-Portable.zip");
            t.Check(portable && *portable == "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", "lowercased + * marker");
            auto mac = ExtractExpectedSha256(sums, "MiDisplay-2.6.0-macOS.zip");
            t.Check(mac && *mac == h3, "./dist/ prefix stripped to basename");
            auto ci = ExtractExpectedSha256(sums, "midisplay-2.6.0-windows-x64-setup.EXE");
            t.Check(ci && *ci == h1, "case-insensitive name");
            auto withPath = ExtractExpectedSha256(sums, "C:\\tmp\\MiDisplay-2.6.0-Windows-x64-Setup.exe");
            t.Check(withPath && *withPath == h1, "target path reduced to basename");

            t.Check(!ExtractExpectedSha256(sums, "missing.exe"), "missing file");
            t.Check(!ExtractExpectedSha256(sums, "short-hash.exe"), "63-char hash rejected");
            t.Check(!ExtractExpectedSha256(sums, "broken-line.txt"), "non-hash rejected");
            t.Check(!ExtractExpectedSha256("", "a.exe"), "empty text");
            t.Check(!ExtractExpectedSha256("# only comment\n", "a.exe"), "comments only");
            t.Check(!ExtractExpectedSha256(sums, ""), "multi-entry without target is ambiguous");

            auto single = ExtractExpectedSha256(h1 + "  only.exe", "");
            t.Check(single && *single == h1, "single entry without target");
        });
    }

    void TestInstallerVerification(TestRunner& t)
    {
        using namespace Updater;

        t.Case("安装包校验：PE 魔数 / 空包 / 大小 / SHA-256 匹配与不匹配", [&] {
            TempDir tmp("verify");
            std::string pe = "MZ" + std::string(4096, '\x90');
            auto good = tmp.path / "good.exe";
            WriteAll(good, pe);
            auto digest = Sha256Hex(pe);

            t.Check(LooksLikePeExecutable(good), "MZ ok");
            auto fileHash = Sha256HexOfFile(good);
            t.Check(fileHash && *fileHash == digest, "file hash == memory hash");

            auto ok = VerifyInstallerFile(good, digest, pe.size());
            t.Check(ok.ok() && ok.actual == digest, "verified");
            auto upper = VerifyInstallerFile(good, "  " + std::string(digest.size(), 'x'), 0);
            t.Check(upper.status == VerifyStatus::ChecksumMismatch, "mismatch");

            std::string uppercaseDigest = digest;
            for (auto& c : uppercaseDigest) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            t.Check(VerifyInstallerFile(good, uppercaseDigest).ok(), "expected hash case-insensitive");

            t.Check(VerifyInstallerFile(good, digest, pe.size() + 1).status == VerifyStatus::SizeMismatch, "size mismatch");

            auto tampered = tmp.path / "tampered.exe";
            WriteAll(tampered, "MZ" + std::string(4095, '\x91'));
            auto tr = VerifyInstallerFile(tampered, digest);
            t.Check(tr.status == VerifyStatus::ChecksumMismatch && tr.actual != digest, "tampered content detected");

            auto empty = tmp.path / "empty.exe";
            WriteAll(empty, "");
            t.Check(VerifyInstallerFile(empty, digest).status == VerifyStatus::TooSmallOrNotPe, "empty package");

            auto html = tmp.path / "error.html";
            WriteAll(html, "<html>" + std::string(4096, ' ') + "</html>");
            t.Check(VerifyInstallerFile(html, Sha256Hex(ReadAll(html))).status == VerifyStatus::TooSmallOrNotPe, "non-PE blocked even if hash matches");

            auto tiny = tmp.path / "tiny.exe";
            WriteAll(tiny, "MZ");
            t.Check(!LooksLikePeExecutable(tiny), "tiny MZ rejected");

            t.Check(VerifyInstallerFile(tmp.path / "nope.exe", digest).status == VerifyStatus::FileMissing, "missing");
            t.Check(!Sha256HexOfFile(tmp.path / "nope.exe").has_value(), "hash of missing file");
        });

        t.Case("升级命令行：原生直拉 GUI Setup.exe（零 PowerShell）/ /LAUNCHAFTERINSTALL & /HEADLESSAFTERINSTALL / /DIR 末尾斜杠清洗", [&] {
            t.Eq(LocalInstallerFileName(*ParseSemVer("windows-v2.7.1")), std::string("MiDisplay-2.7.1-Setup.exe"), "local name");
            t.Check(BuildSilentInstallArgs() ==
                L"/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP- /CLOSEAPPLICATIONS /FORCECLOSEAPPLICATIONS /LAUNCHAFTERINSTALL",
                "desktop inno args include /SP- and /LAUNCHAFTERINSTALL");
            t.Check(BuildSilentInstallArgs(true) ==
                L"/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP- /CLOSEAPPLICATIONS /FORCECLOSEAPPLICATIONS /HEADLESSAFTERINSTALL",
                "headless inno args include /SP- and /HEADLESSAFTERINSTALL");

            auto cmd = BuildUpgradeCommandLine(
                L"C:\\Users\\A B\\AppData\\Local\\Temp\\MiDisplay-Update\\MiDisplay-2.7.1-Setup.exe",
                L"C:\\Users\\A B\\AppData\\Local\\Programs\\MiDisplay\\midisplayd.exe",
                L"C:\\Users\\A B\\AppData\\Local\\Temp\\MiDisplay-Update\\install.log");
            t.Check(cmd.find(L"powershell") == std::wstring::npos, "zero powershell wrapper");
            t.Check(cmd.rfind(L"\"C:\\Users\\A B\\AppData\\Local\\Temp\\MiDisplay-Update\\MiDisplay-2.7.1-Setup.exe\" ", 0) == 0,
                "quoted GUI Setup.exe launched directly");
            t.Check(cmd.find(L"/LAUNCHAFTERINSTALL") != std::wstring::npos, "explicit relaunch flag present");
            t.Check(cmd.find(L"/HEADLESSAFTERINSTALL") == std::wstring::npos, "desktop mode omits /HEADLESSAFTERINSTALL");
            t.Check(cmd.find(L"/DIR=\"C:\\Users\\A B\\AppData\\Local\\Programs\\MiDisplay\"") != std::wstring::npos,
                "appExePath automatically normalized to parent /DIR without trailing backslash");
            t.Check(cmd.find(L"/LOG=\"C:\\Users\\A B\\AppData\\Local\\Temp\\MiDisplay-Update\\install.log\"") != std::wstring::npos,
                "installer log flag present");

            // Headless auto-update (§6.3): passes /HEADLESSAFTERINSTALL instead of /LAUNCHAFTERINSTALL
            auto headlessCmd = BuildUpgradeCommandLine(
                L"C:\\Users\\A B\\AppData\\Local\\Temp\\MiDisplay-Update\\MiDisplay-2.7.1-Setup.exe",
                L"C:\\Users\\A B\\AppData\\Local\\Programs\\MiDisplay\\midisplayd.exe",
                L"C:\\Users\\A B\\AppData\\Local\\Temp\\MiDisplay-Update\\install.log",
                /*headlessAfterInstall=*/true);
            t.Check(headlessCmd.find(L"powershell") == std::wstring::npos, "headless upgrade has zero powershell wrapper");
            t.Check(headlessCmd.find(L"/HEADLESSAFTERINSTALL") != std::wstring::npos, "headless flag present");
            t.Check(headlessCmd.find(L"/LAUNCHAFTERINSTALL") == std::wstring::npos, "headless mode omits desktop relaunch flag");
            t.Check(headlessCmd.find(L"/DIR=\"C:\\Users\\A B\\AppData\\Local\\Programs\\MiDisplay\"") != std::wstring::npos,
                "headless upgrade preserves parent /DIR");

            // 目录直接传入且末尾带反斜杠时必须剥离，防止 \" 吞掉闭合引号
            auto trailingSlash = BuildUpgradeCommandLine(
                L"C:\\Temp\\MiDisplay-2.7.1-Setup.exe",
                L"D:\\Apps\\MiDisplay\\");
            t.Check(trailingSlash.find(L"/DIR=\"D:\\Apps\\MiDisplay\"") != std::wstring::npos, "trailing backslash stripped");
            t.Check(trailingSlash.find(L"MiDisplay\\\"") == std::wstring::npos, "no escaped quote at end of /DIR");

            // 便携版运行时未传目标安装目录：不包含 /DIR=
            auto portable = BuildUpgradeCommandLine(L"C:\\Temp\\MiDisplay-2.7.1-Setup.exe");
            t.Check(portable.find(L"/DIR=") == std::wstring::npos, "portable omits /DIR");
            t.Check(portable.find(L"/LAUNCHAFTERINSTALL") != std::wstring::npos, "portable still requests post-install launch");
        });
    }
}

int main()
{
    try
    {
        TestRunner t;
        std::cout << "Running Windows AppLogger & Updater C++20 Tests:\n";
        TestSanitize(t);
        TestLoggerBasics(t);
        TestAsyncLogger(t);
        TestRotationAndExport(t);
        TestSemVer(t);
        TestReleaseParsing(t);
        TestSha256(t);
        TestInstallerVerification(t);
        std::cout << "All " << t.passed << " test cases passed.\n";
        return 0;
    }
    catch (std::exception const& error)
    {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
