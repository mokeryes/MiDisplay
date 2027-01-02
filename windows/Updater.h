#pragma once

// 应用内检查更新与免卸载一键覆盖升级（对标 macos UpdateChecker.swift + AppUpdater.swift）。
//
// 分层：
//  1) 纯 C++20 跨平台协议层（SemVer / GitHub Release JSON 解析 / SHA256SUMS 提取 / SHA-256 / 安装包校验 /
//     升级命令行拼装）—— 可直接在 macOS clang++ 下做全量单元测试；
//  2) Win32 执行层（#ifdef _WIN32）：WinHTTP 检查与下载（自动跟随 302）、BCrypt SHA-256 强校验、
//     脱离进程树的静默升级拉起。需要链接 winhttp.lib / bcrypt.lib（由 #pragma comment 自动带入）。

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace MiDisplay::Updater
{
    inline constexpr std::string_view kReleasesEndpointHost = "api.github.com";
    inline constexpr std::string_view kReleasesEndpointPath = "/repos/mokeryes/MiDisplay/releases?per_page=15";
    inline constexpr std::string_view kFallbackReleasePage = "https://github.com/mokeryes/MiDisplay/releases";
    inline constexpr std::string_view kSilentInstallArgs =
        "/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP- /CLOSEAPPLICATIONS /FORCECLOSEAPPLICATIONS /LAUNCHAFTERINSTALL";
    inline constexpr std::string_view kSilentHeadlessInstallArgs =
        "/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP- /CLOSEAPPLICATIONS /FORCECLOSEAPPLICATIONS /HEADLESSAFTERINSTALL";

    // ------------------------------------------------------------------ SemVer

    struct SemVer
    {
        int major{ 0 };
        int minor{ 0 };
        int patch{ 0 };
        // 预发布标识（如 "dev.18"），空表示正式版
        std::string prerelease{};

        bool IsPrerelease() const noexcept { return !prerelease.empty(); }
        // "2.5.2" / "2.5.2-dev.18"
        std::string ToString() const;

        // <0: 小于 other；0: 相等；>0: 大于 other。正式版 > 同号预发布版。
        int Compare(SemVer const& other) const noexcept;

        friend bool operator==(SemVer const& a, SemVer const& b) noexcept { return a.Compare(b) == 0; }
        friend bool operator!=(SemVer const& a, SemVer const& b) noexcept { return a.Compare(b) != 0; }
        friend bool operator<(SemVer const& a, SemVer const& b) noexcept { return a.Compare(b) < 0; }
        friend bool operator>(SemVer const& a, SemVer const& b) noexcept { return a.Compare(b) > 0; }
        friend bool operator<=(SemVer const& a, SemVer const& b) noexcept { return a.Compare(b) <= 0; }
        friend bool operator>=(SemVer const& a, SemVer const& b) noexcept { return a.Compare(b) >= 0; }
    };

    // 解析 "2.5.2" / "v2.5.2" / "windows-v2.5.2" / "macos-v2.5.2" / "2.5.2-dev.18"（忽略 +build 元数据）
    std::optional<SemVer> ParseSemVer(std::string_view raw);

    // 仅接纳通用 `v<semver>` 与 `windows-v<semver>` 发布标签；忽略 `macos-v*` 及其他标签。
    std::optional<SemVer> ParseWindowsReleaseTag(std::string_view tagName);

    // ------------------------------------------------------------------ GitHub Release 解析

    struct ReleaseAssetInfo
    {
        SemVer version{};
        std::string tagName{};
        std::string installerName{};   // MiDisplay-<ver>-Windows-x64-Setup.exe
        std::string installerUrl{};
        std::uint64_t installerSize{ 0 }; // 0 = 未知（GitHub JSON 缺失或超出解析器整数上限）
        std::string checksumName{};    // MiDisplay-<ver>-Windows-x64-SHA256SUMS.txt 或 SHA256SUMS.txt
        std::string checksumUrl{};     // 可能为空
        std::string releaseNotes{};
        std::string releasePageUrl{};
    };

    enum class UpdateStatus
    {
        UpToDate,
        Available,
        InvalidJson,
    };

    struct UpdateCheckResult
    {
        UpdateStatus status{ UpdateStatus::UpToDate };
        std::string currentVersion{};
        ReleaseAssetInfo release{}; // 仅 Available 时有效
    };

    // 从 GitHub `/releases` 数组（或单个 release 对象）中挑选最新 Windows 正式版并与 currentVersion 比较。
    //  - 跳过 draft / prerelease，以及带预发布后缀的标签；
    //  - 标签须为 v* 或 windows-v*；必须含 MiDisplay-*-Windows-x64-Setup.exe 资产；
    //  - 校验和资产优先 MiDisplay-*-Windows-x64-SHA256SUMS.txt，其次通用 SHA256SUMS.txt。
    UpdateCheckResult ParseLatestReleaseJson(std::string_view jsonBody, SemVer const& currentVersion);

    // 资产名匹配（大小写不敏感）
    bool IsWindowsInstallerAssetName(std::string_view name);
    bool IsWindowsChecksumAssetName(std::string_view name);

    // ------------------------------------------------------------------ SHA-256

    // 从标准 `sha256sum` 文本中提取目标文件的 64 位小写十六进制摘要。
    // targetFileName 为空时：仅当文本只有一条记录才返回。
    std::optional<std::string> ExtractExpectedSha256(std::string_view sumsContent, std::string_view targetFileName);

    // 纯 C++ 实现（单测与非 Windows 平台使用；Windows 文件校验走 BCrypt）
    std::string Sha256Hex(std::string_view data);
    // Windows 下使用 BCrypt，其他平台使用纯 C++ 实现。失败返回 nullopt。
    std::optional<std::string> Sha256HexOfFile(std::filesystem::path const& file);

    // ------------------------------------------------------------------ 安装包校验 / 命令行

    enum class VerifyStatus
    {
        Ok,
        FileMissing,
        TooSmallOrNotPe,   // 空包 / 非 PE（缺少 'MZ' 魔数）
        SizeMismatch,
        ChecksumMismatch,
        HashFailed,
    };

    struct VerifyResult
    {
        VerifyStatus status{ VerifyStatus::Ok };
        std::string expected{};
        std::string actual{};
        bool ok() const noexcept { return status == VerifyStatus::Ok; }
    };

    // PE 头基础完整性：>= 1 KB 且以 'MZ' 开头
    bool LooksLikePeExecutable(std::filesystem::path const& file);

    // 校验顺序：存在 -> PE 魔数 -> （expectedSize>0 时）大小 -> SHA-256。
    // 摘要不一致时调用方负责删除文件（DownloadAndVerifyUpdate 已处理）。
    VerifyResult VerifyInstallerFile(std::filesystem::path const& file, std::string_view expectedSha256Hex,
        std::uint64_t expectedSize = 0);

    // `MiDisplay-<ver>-Setup.exe`
    std::string LocalInstallerFileName(SemVer const& version);

    // Inno Setup 静默覆盖安装基础参数（默认 /LAUNCHAFTERINSTALL；无头引擎模式使用 /HEADLESSAFTERINSTALL）
    std::wstring BuildSilentInstallArgs(bool headlessAfterInstall = false);

    // 拼装传给 Setup.exe 的参数串（自动剥离目录末尾斜杠，防止 Win32 CommandLineToArgvW 将 \" 误解析为转义引号）
    std::wstring BuildInstallerParameters(
        std::wstring const& targetInstallDir = {},
        std::wstring const& logFilePath = {},
        bool headlessAfterInstall = false);

    // 原生直拉 GUI 安装包命令行（零 PowerShell / 零控制台闪烁）：
    //   "<installerPath>" /VERYSILENT ... [/LAUNCHAFTERINSTALL | /HEADLESSAFTERINSTALL] [/DIR="<targetDir>"] [/LOG="<logFilePath>"]
    // 若传入的 targetPath 以 .exe 结尾（兼容旧调用签名传入 appExePath），自动取其父目录作为 /DIR。
    std::wstring BuildUpgradeCommandLine(
        std::wstring const& installerPath,
        std::wstring const& targetInstallDirOrAppExe = {},
        std::wstring const& logFilePath = {},
        bool headlessAfterInstall = false);

    // ------------------------------------------------------------------ 错误 / 回调

    enum class UpdateErrorCode
    {
        None,
        InvalidCurrentVersion,
        InvalidJson,
        Network,
        HttpStatus,
        Cancelled,
        Io,
        ChecksumMissing,
        ChecksumMismatch,
        InvalidInstaller,
        LaunchFailed,
        Unsupported,
    };

    struct UpdateError
    {
        UpdateErrorCode code{ UpdateErrorCode::None };
        int httpStatus{ 0 };
        std::string message{};
        bool ok() const noexcept { return code == UpdateErrorCode::None; }
    };

    struct CheckOutcome
    {
        UpdateCheckResult result{};
        UpdateError error{};
    };

    struct DownloadOutcome
    {
        std::filesystem::path installerPath{};
        UpdateError error{};
        bool ok() const noexcept { return error.ok(); }
    };

    // downloadedBytes, totalBytes(0=未知), percent(0..100，未知总量时为 -1)
    using ProgressCallback = std::function<void(std::uint64_t downloadedBytes, std::uint64_t totalBytes, int percent)>;

#ifdef _WIN32
    // 使用 WinHTTP 访问 GitHub Releases API（User-Agent: MiDisplay-Windows/<ver>，8 秒超时）
    CheckOutcome CheckForUpdates(std::string const& currentVersion);

    // 流式下载到 %TEMP%\MiDisplay-Update\MiDisplay-<ver>-Setup.exe 并做 SHA-256 / PE 强校验。
    // cancelFlag 置位后立即中断并清理半成品；校验失败会删除安装包。
    DownloadOutcome DownloadAndVerifyUpdate(ReleaseAssetInfo const& info, std::atomic<bool>& cancelFlag,
        ProgressCallback onProgress);

    // 先拉起脱离进程树的静默安装程序（headlessAfterInstall=true 时传 /HEADLESSAFTERINSTALL 令新版以 --daemon 重启），
    // 再执行 onBeforeTerminate()（发送 ui.quit、还原 Gamma/背光、释放互斥体并退出消息循环；须在 UI 线程调用）。
    UpdateError LaunchSilentUpgradeAndExit(std::filesystem::path const& verifiedInstallerPath,
        std::function<void()> onBeforeTerminate,
        bool headlessAfterInstall = false);
#endif
}
