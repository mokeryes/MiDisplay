#pragma once

// MiDisplay Windows Engine Launch Options & Isolation Helpers.
// Pure C++20 (zero Win32 dependency in the parser core) so it compiles and unit-tests
// cleanly under both MSVC (/std:c++20 /MD) and macOS clang++ (-std=c++20).

#include "PeerProtocol.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace MiDisplay
{
    struct EngineLaunchOptions
    {
        // --daemon / --headless: run service engine without Win32 tray icon or pre-started MiDisplayUI.exe
        bool daemonMode{ false };
        // --no-lan-bind: skip UDP 49527, TCP 49528-49529, and UDP 49530 listeners for isolated E2E runs
        bool noLanBind{ false };
        // --login: started from HKCU\...\Run\MiDisplay at user logon
        bool loginLaunch{ false };
        // --config-dir <dir> or MIDISPLAY_CONFIG_DIR env override (UTF-8)
        std::string configDirUtf8;
        // True when --config-dir was explicitly passed on command line (vs inherited from env)
        bool configDirFromCli{ false };
        // Non-empty if CLI arguments failed validation
        bool invalidArgs{ false };
        std::string errorMessage;

        bool HasIsolatedConfigDir() const noexcept
        {
            return !configDirUtf8.empty();
        }

        bool operator==(EngineLaunchOptions const&) const = default;
    };

    namespace LaunchOptions
    {
        inline std::string TrimAscii(std::string_view sv)
        {
            size_t begin = 0;
            size_t end = sv.size();
            while (begin < end && (sv[begin] == ' ' || sv[begin] == '\t' || sv[begin] == '\r' || sv[begin] == '\n'))
            {
                ++begin;
            }
            while (end > begin && (sv[end - 1] == ' ' || sv[end - 1] == '\t' || sv[end - 1] == '\r' || sv[end - 1] == '\n'))
            {
                --end;
            }
            return std::string(sv.substr(begin, end - begin));
        }

        // Canonicalize config dir string for deterministic short hashing across slash styles / case on Windows.
        inline std::string CanonicalizeConfigDirForHash(std::string_view rawDirUtf8)
        {
            std::string normalized = TrimAscii(rawDirUtf8);
            for (char& ch : normalized)
            {
                if (ch == '\\') ch = '/';
                else if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            while (normalized.size() > 1u && normalized.back() == '/')
            {
                // Keep drive root like "c:/" intact
                if (normalized.size() == 3u && normalized[1] == ':') break;
                normalized.pop_back();
            }
            return normalized;
        }

        // 8-char lowercase hex hash derived from canonical config dir.
        // Step B may supply the exact BLAKE3 hash8 returned by md_control_*; this SHA-256 fallback
        // guarantees deterministic isolation in Step A and in pure C++ unit tests.
        inline std::string ComputeConfigDirHash8(std::string_view configDirUtf8)
        {
            std::string const canon = CanonicalizeConfigDirForHash(configDirUtf8);
            if (canon.empty()) return {};
            auto const digest = PeerProtocol::Sha256(
                reinterpret_cast<uint8_t const*>(canon.data()),
                canon.size());
            return PeerProtocol::BytesToHex(digest.data(), 4u); // 8 lowercase hex chars
        }

        inline bool IsValidHash8(std::string_view hash8) noexcept
        {
            if (hash8.size() != 8u) return false;
            for (char ch : hash8)
            {
                bool const isHex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
                if (!isHex) return false;
            }
            return true;
        }

        inline std::string ResolveHash8(
            EngineLaunchOptions const& options,
            std::string_view externalHash8 = {})
        {
            if (!options.HasIsolatedConfigDir()) return {};
            if (IsValidHash8(externalHash8)) return std::string(externalHash8);
            return ComputeConfigDirHash8(options.configDirUtf8);
        }

        // Default single-instance mutex preserves legacy second-launch panel toggle;
        // isolated --config-dir uses Local\MiDisplay.Engine.<hash8> per Spec §2.1.
        inline std::string BuildInstanceMutexNameUtf8(
            EngineLaunchOptions const& options,
            std::string_view externalHash8 = {})
        {
            if (!options.HasIsolatedConfigDir())
            {
                return "Local\\MiDisplay.Tray.SingleInstance";
            }
            return "Local\\MiDisplay.Engine." + ResolveHash8(options, externalHash8);
        }

        inline std::string BuildHostWindowTitleUtf8(
            EngineLaunchOptions const& options,
            std::string_view externalHash8 = {})
        {
            if (!options.HasIsolatedConfigDir())
            {
                return "MiDisplay";
            }
            return "MiDisplay [" + ResolveHash8(options, externalHash8) + "]";
        }

        // Parse engine CLI arguments (excluding argv[0] program name) plus optional MIDISPLAY_CONFIG_DIR env.
        inline EngineLaunchOptions ParseArgsUtf8(
            std::vector<std::string> const& args,
            std::optional<std::string> const& envConfigDirUtf8 = std::nullopt)
        {
            EngineLaunchOptions out{};
            if (envConfigDirUtf8.has_value())
            {
                std::string trimmed = TrimAscii(*envConfigDirUtf8);
                if (!trimmed.empty())
                {
                    out.configDirUtf8 = std::move(trimmed);
                }
            }

            constexpr std::string_view kConfigDirEqPrefix = "--config-dir=";

            for (size_t i = 0; i < args.size(); ++i)
            {
                std::string_view const arg = args[i];
                if (arg.empty()) continue;

                if (arg == "--daemon" || arg == "--headless")
                {
                    out.daemonMode = true;
                }
                else if (arg == "--no-lan-bind")
                {
                    out.noLanBind = true;
                }
                else if (arg == "--login")
                {
                    out.loginLaunch = true;
                }
                else if (arg == "--config-dir")
                {
                    if (i + 1u >= args.size())
                    {
                        out.invalidArgs = true;
                        out.errorMessage = "--config-dir requires a directory path argument";
                        return out;
                    }
                    std::string dir = TrimAscii(args[++i]);
                    if (dir.empty() || dir.rfind("--", 0) == 0)
                    {
                        out.invalidArgs = true;
                        out.errorMessage = "--config-dir requires a non-empty directory path";
                        return out;
                    }
                    out.configDirUtf8 = std::move(dir);
                    out.configDirFromCli = true;
                }
                else if (arg.rfind(kConfigDirEqPrefix, 0) == 0)
                {
                    std::string dir = TrimAscii(arg.substr(kConfigDirEqPrefix.size()));
                    if (dir.empty())
                    {
                        out.invalidArgs = true;
                        out.errorMessage = "--config-dir= requires a non-empty directory path";
                        return out;
                    }
                    out.configDirUtf8 = std::move(dir);
                    out.configDirFromCli = true;
                }
                // Ignore unknown legacy/shell-injected flags cleanly so Explorer/installer launches never fail.
            }
            return out;
        }

#ifdef _WIN32
        inline std::string WideToUtf8Local(std::wstring_view wide)
        {
            if (wide.empty()) return {};
            int const len = ::WideCharToMultiByte(
                CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
            if (len <= 0) return {};
            std::string out(static_cast<size_t>(len), '\0');
            ::WideCharToMultiByte(
                CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), len, nullptr, nullptr);
            return out;
        }

        inline std::wstring Utf8ToWideLocal(std::string_view utf8)
        {
            if (utf8.empty()) return {};
            int const len = ::MultiByteToWideChar(
                CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
            if (len <= 0) return {};
            std::wstring out(static_cast<size_t>(len), L'\0');
            ::MultiByteToWideChar(
                CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
            return out;
        }

        inline std::wstring BuildInstanceMutexNameW(
            EngineLaunchOptions const& options,
            std::string_view externalHash8 = {})
        {
            return Utf8ToWideLocal(BuildInstanceMutexNameUtf8(options, externalHash8));
        }

        inline std::wstring BuildHostWindowTitleW(
            EngineLaunchOptions const& options,
            std::string_view externalHash8 = {})
        {
            return Utf8ToWideLocal(BuildHostWindowTitleUtf8(options, externalHash8));
        }

        inline EngineLaunchOptions ParseCurrentProcessCommandLine()
        {
            std::vector<std::string> args;
            int argc = 0;
            if (LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc))
            {
                for (int i = 1; i < argc; ++i)
                {
                    if (argv[i] != nullptr)
                    {
                        args.push_back(WideToUtf8Local(argv[i]));
                    }
                }
                ::LocalFree(argv);
            }

            std::optional<std::string> envConfigDir;
            wchar_t envBuf[4096]{};
            DWORD const envLen = ::GetEnvironmentVariableW(
                L"MIDISPLAY_CONFIG_DIR", envBuf, static_cast<DWORD>(std::size(envBuf)));
            if (envLen > 0u && envLen < std::size(envBuf))
            {
                envConfigDir = WideToUtf8Local(std::wstring_view(envBuf, envLen));
            }
            return ParseArgsUtf8(args, envConfigDir);
        }
#endif
    } // namespace LaunchOptions
} // namespace MiDisplay
