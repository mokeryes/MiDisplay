#pragma once

#include "bridge_types.hpp"
#include "ipc_protocol.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace MiDisplay::GpuiIpc
{

inline constexpr size_t kMaxBannerTitleScalars = 96u;
inline constexpr size_t kMaxBannerDetailScalars = 128u;
inline constexpr double kBannerDedupeWindowSec = 1.0;
inline constexpr const char* kRecordingHotkeyHint = "请按下快捷键 · Esc 取消";

// Pure C++20 G8 preferences, notifications/HUD, Windows S05 brightness hotkeys,
// and rust-core EngineDiagnostics projection (zero <windows.h> dependency).

struct PreferenceTargetDto
{
    uint32_t id{ 0u };
    std::string label;

    bool operator==(const PreferenceTargetDto&) const = default;
};

struct PreferenceLevelDto
{
    std::string label;
    uint32_t value{ 0u };
    bool volume{ false };
    bool muted{ false };
    std::string detail;
    std::optional<std::array<int32_t, 4>> targetRect;

    bool operator==(const PreferenceLevelDto&) const = default;
};

struct PreferenceBannerDto
{
    uint32_t kind{ 0u };
    std::string title;
    std::string detail;
    uint32_t page{ 0u };
    uint32_t screen{ 0u };

    bool operator==(const PreferenceBannerDto&) const = default;
};

struct EngineDiagnosticsDto
{
    std::string abiVersion;       // e.g. "1.0 (0x00010000)"
    std::string audioBackend;     // "rustSyncV3" | "legacy"
    std::string kvmBackend;       // "rustCoreV3" | "legacy"
    std::string transferBackend;  // "rustCoreV3" | "legacy"
    std::string transferProtocol; // "v3-blake3-lz4" | "v2-legacy"
    uint32_t kvmPollingHz{ 0u };
    int32_t peerRttUs{ -1 };

    bool operator==(const EngineDiagnosticsDto&) const = default;
};

struct PreferencesStateDto
{
    bool login{ false };
    bool dock{ false };
    bool brightness{ false };
    bool wheelReverse{ false };
    bool trackpadReverse{ false };
    bool debug{ false };
    bool hud{ true };
    bool files{ true };
    bool devices{ true };
    bool approval{ false };
    std::string loginError;
    InputServicePresentation inputService;
    bool bluetooth{ false };
    std::string network;
    bool tap{ false };
    std::string version;
    std::string update;
    std::string action;
    std::string size;
    std::string feedback;
    std::vector<PreferenceTargetDto> targets;
    uint32_t selected{ 0u };
    std::string brightnessUpKey;
    std::string brightnessDownKey;
    std::optional<PreferenceLevelDto> level;
    std::optional<PreferenceBannerDto> banner;
    std::optional<EngineDiagnosticsDto> engine;
};

enum class UpdatePhase : uint8_t
{
    Idle = 0,
    Checking,
    UpToDate,
    Available,
    Downloading,
    Verifying,
    Installing,
    Failed,
};

struct UpdateStateInput
{
    UpdatePhase phase{ UpdatePhase::Idle };
    std::string version;
    double progress{ 0.0 };
    std::string errorMessage;
};

struct BrightnessTargetInput
{
    std::string stableKey;
    std::string label;
};

struct EngineDiagnosticsInput
{
    uint32_t coreAbiVersion{ 0u };
    bool audioRustV3{ true };
    bool kvmRustV3{ true };
    bool transferRustV3{ true };
    bool transferProtocolV3{ false };
    uint32_t kvmPollingHz{ 0u };
    bool peerConnected{ false };
    int32_t peerRttUs{ -1 };
};

struct PreferencesHostSnapshot
{
    bool login{ false };
    bool approval{ false };
    std::string loginError;
    bool brightnessEnabled{ false };
    bool wheelReverse{ false };
    bool trackpadReverse{ false };
    bool brightnessHookActive{ false };
    std::string selectedBrightnessTargetKey; // "cursor", "selected", "all", or "monitor:<key>"
    std::vector<BrightnessTargetInput> monitorTargets;
    std::string brightnessUpKey;
    std::string brightnessDownKey;
    bool recordingBrightnessUp{ false };
    bool recordingBrightnessDown{ false };
    bool hudEnabled{ true };
    bool filesNoticeEnabled{ true };
    bool devicesNoticeEnabled{ true };
    InputServicePresentation inputService;
    bool bluetoothRadioReady{ false };
    bool firewallAllowed{ false };
    bool firewallChecking{ false };
    bool debugLogging{ false };
    std::string version;
    std::string logSizeText;
    std::string feedback;
    UpdateStateInput update;
    std::optional<EngineDiagnosticsInput> engine;
};

// Abstract host backend decoupling pure C++20 preferences logic from Win32 Config/Updater/AppLogger.
struct IPreferencesBackend
{
    virtual ~IPreferencesBackend() = default;

    virtual bool RefreshSystemStatus() = 0;
    virtual bool SetLaunchAtLogin(bool enabled) = 0;
    virtual bool OpenStartupSettings() = 0;
    virtual bool SetCaptureBrightnessKeys(bool enabled) = 0;
    virtual bool SetScrollReverse(bool trackpad, bool enabled) = 0;
    virtual bool SetBrightnessTarget(std::string_view targetKey) = 0;
    virtual bool RecordBrightnessHotkey(bool isUp, std::string_view capturedSpec) = 0;
    virtual bool ClearBrightnessHotkey(bool isUp) = 0;
    virtual bool SetHudEnabled(bool enabled) = 0;
    virtual bool SetFilesNoticeEnabled(bool enabled) = 0;
    virtual bool SetDevicesNoticeEnabled(bool enabled) = 0;
    virtual bool ConfigureInputServiceAccess() = 0;
    virtual bool OpenBluetoothSettings() = 0;
    virtual bool AllowFirewallRules() = 0;
    virtual bool SetDebugLogging(bool enabled) = 0;
    virtual bool OpenLogsFolder() = 0;
    virtual bool ExportCombinedLog(std::string_view targetPath) = 0;
    virtual bool ClearLogs() = 0;
    virtual bool CheckForUpdates() = 0;
    virtual bool InstallAvailableUpdate() = 0;
    virtual bool CancelUpdateDownload() = 0;
    virtual bool PreviewHud() = 0;
    virtual bool PreviewNotice() = 0;
};

inline std::string FormatAbiVersion(uint32_t abi)
{
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%u.%u (0x%08X)", abi >> 16, abi & 0xFFFFu, abi);
    return std::string(buf);
}

namespace detail::prefs
{

inline std::string TruncateUtf8Scalars(std::string_view src, size_t maxScalars)
{
    std::string out;
    out.reserve((std::min)(src.size(), maxScalars * 4u));
    size_t i = 0u;
    size_t count = 0u;
    const size_t n = src.size();
    while (i < n && count < maxScalars)
    {
        unsigned char const b0 = static_cast<unsigned char>(src[i]);
        size_t seqLen = 1u;
        if (b0 < 0x80u)
        {
            seqLen = 1u;
        }
        else if ((b0 & 0xE0u) == 0xC0u && i + 1u < n &&
                 (static_cast<unsigned char>(src[i + 1u]) & 0xC0u) == 0x80u)
        {
            unsigned char const b1 = static_cast<unsigned char>(src[i + 1u]);
            uint32_t const cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
            if (cp >= 0x80u)
            {
                seqLen = 2u;
            }
            else
            {
                out.append("\xEF\xBF\xBD");
                ++i;
                ++count;
                continue;
            }
        }
        else if ((b0 & 0xF0u) == 0xE0u && i + 2u < n &&
                 (static_cast<unsigned char>(src[i + 1u]) & 0xC0u) == 0x80u &&
                 (static_cast<unsigned char>(src[i + 2u]) & 0xC0u) == 0x80u)
        {
            unsigned char const b1 = static_cast<unsigned char>(src[i + 1u]);
            unsigned char const b2 = static_cast<unsigned char>(src[i + 2u]);
            uint32_t const cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
            if (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu))
            {
                seqLen = 3u;
            }
            else
            {
                out.append("\xEF\xBF\xBD");
                ++i;
                ++count;
                continue;
            }
        }
        else if ((b0 & 0xF8u) == 0xF0u && i + 3u < n &&
                 (static_cast<unsigned char>(src[i + 1u]) & 0xC0u) == 0x80u &&
                 (static_cast<unsigned char>(src[i + 2u]) & 0xC0u) == 0x80u &&
                 (static_cast<unsigned char>(src[i + 3u]) & 0xC0u) == 0x80u)
        {
            unsigned char const b1 = static_cast<unsigned char>(src[i + 1u]);
            unsigned char const b2 = static_cast<unsigned char>(src[i + 2u]);
            unsigned char const b3 = static_cast<unsigned char>(src[i + 3u]);
            uint32_t const cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) |
                                ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
            if (cp >= 0x10000u && cp <= 0x10FFFFu)
            {
                seqLen = 4u;
            }
            else
            {
                out.append("\xEF\xBF\xBD");
                ++i;
                ++count;
                continue;
            }
        }
        else
        {
            out.append("\xEF\xBF\xBD");
            ++i;
            ++count;
            continue;
        }
        out.append(src.data() + i, seqLen);
        i += seqLen;
        ++count;
    }
    return out;
}

inline EngineDiagnosticsDto BuildEngineDiagnostics(const EngineDiagnosticsInput& in)
{
    EngineDiagnosticsDto out{};
    out.abiVersion = FormatAbiVersion(in.coreAbiVersion);
    out.audioBackend = in.audioRustV3 ? "rustSyncV3" : "legacy";
    out.kvmBackend = in.kvmRustV3 ? "rustCoreV3" : "legacy";
    out.transferBackend = in.transferRustV3 ? "rustCoreV3" : "legacy";
    out.transferProtocol = in.transferProtocolV3 ? "v3-blake3-lz4" : "v2-legacy";
    out.kvmPollingHz = in.kvmPollingHz;
    out.peerRttUs = (!in.peerConnected || in.peerRttUs < 0) ? -1 : in.peerRttUs;
    return out;
}

inline void FormatUpdateState(const UpdateStateInput& in, std::string& outText, std::string& outAction)
{
    outAction = "check";
    outText = "检查是否有新版本";
    switch (in.phase)
    {
    case UpdatePhase::Idle:
        break;
    case UpdatePhase::Checking:
        outText = "正在检查更新";
        outAction.clear();
        break;
    case UpdatePhase::UpToDate:
        outText = in.version.empty() ? "已是最新版本" : ("已是最新版本 · " + in.version);
        break;
    case UpdatePhase::Available:
        outText = in.version.empty() ? "可用版本" : ("可用版本 · " + in.version);
        outAction = "install";
        break;
    case UpdatePhase::Downloading:
    {
        double const clamped = std::isfinite(in.progress) ? std::clamp(in.progress, 0.0, 1.0) : 0.0;
        int const percent = static_cast<int>(clamped * 100.0);
        outText = "正在下载 " + in.version + " · " + std::to_string(percent) + "%";
        outAction = "cancel";
        break;
    }
    case UpdatePhase::Verifying:
        outText = "正在校验 " + in.version;
        outAction.clear();
        break;
    case UpdatePhase::Installing:
        outText = "正在安装 " + in.version;
        outAction.clear();
        break;
    case UpdatePhase::Failed:
        outText = in.errorMessage;
        break;
    }
}

} // namespace detail::prefs

inline bool SerializePreferencesSection(JsonWriter& w, const PreferencesStateDto& p)
{
    w.BeginObject();
    w.KeyBool("login", p.login);
    w.KeyBool("dock", p.dock);
    w.KeyBool("brightness", p.brightness);
    w.Key("wheel");
    w.BeginObject();
    w.KeyBool("reverse", p.wheelReverse);
    w.KeyBool("trackpadReverse", p.trackpadReverse);
    w.EndObject();
    w.KeyBool("debug", p.debug);
    w.KeyBool("hud", p.hud);
    w.KeyBool("files", p.files);
    w.KeyBool("devices", p.devices);
    w.KeyBool("approval", p.approval);
    w.KeyString("loginError", p.loginError);
    w.KeyBool("access", p.inputService.access);
    // HUD-only snapshots can precede the first host status update.
    if (!p.inputService.detail.empty())
    {
        w.Key("inputService");
        w.BeginObject();
        w.KeyString("detail", p.inputService.detail);
        w.KeyString("action", p.inputService.actionLabel);
        w.EndObject();
    }
    w.KeyBool("bluetooth", p.bluetooth);
    w.KeyString("network", p.network);
    w.KeyBool("tap", p.tap);
    w.KeyString("version", p.version);
    w.KeyString("update", p.update);
    w.KeyString("action", p.action);
    w.KeyString("size", p.size);
    w.KeyString("feedback", p.feedback);

    w.Key("targets");
    w.BeginArray();
    for (const auto& t : p.targets)
    {
        w.BeginObject();
        w.KeyUint("id", t.id);
        w.KeyString("label", t.label);
        w.EndObject();
    }
    w.EndArray();

    w.KeyUint("selected", p.selected);
    w.KeyString("brightnessUpKey", p.brightnessUpKey);
    w.KeyString("brightnessDownKey", p.brightnessDownKey);

    if (p.level.has_value())
    {
        w.Key("level");
        w.BeginObject();
        w.KeyString("label", p.level->label);
        w.KeyUint("value", p.level->value);
        w.KeyBool("volume", p.level->volume);
        w.KeyBool("muted", p.level->muted);
        if (!p.level->detail.empty())
        {
            w.KeyString("detail", p.level->detail);
        }
        if (p.level->targetRect.has_value())
        {
            const auto& r = *p.level->targetRect;
            w.Key("targetRect");
            w.BeginArray();
            w.Int(r[0]);
            w.Int(r[1]);
            w.Int(r[2]);
            w.Int(r[3]);
            w.EndArray();
        }
        w.EndObject();
    }

    if (p.banner.has_value())
    {
        w.Key("banner");
        w.BeginObject();
        w.KeyUint("kind", p.banner->kind);
        w.KeyString("title", p.banner->title);
        w.KeyString("detail", p.banner->detail);
        w.KeyUint("page", p.banner->page);
        w.KeyUint("screen", p.banner->screen);
        w.EndObject();
    }

    if (p.engine.has_value())
    {
        const auto& e = *p.engine;
        w.Key("engine");
        w.BeginObject();
        w.KeyString("abiVersion", e.abiVersion);
        w.KeyString("audioBackend", e.audioBackend);
        w.KeyString("kvmBackend", e.kvmBackend);
        w.KeyString("transferBackend", e.transferBackend);
        w.KeyString("transferProtocol", e.transferProtocol);
        w.KeyUint("kvmPollingHz", e.kvmPollingHz);
        w.KeyInt("peerRttUs", e.peerRttUs);
        w.EndObject();
    }

    w.EndObject();
    return false;
}

inline std::optional<std::array<int32_t, 4>> ExtractLevelTargetRectFromSnapshotJson(std::string_view json) noexcept
{
    auto skipWs = [&](size_t& pos) noexcept {
        while (pos < json.size() &&
               (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n'))
        {
            ++pos;
        }
    };
    auto skipString = [&](size_t& pos) noexcept -> bool {
        if (pos >= json.size() || json[pos] != '"') return false;
        ++pos;
        while (pos < json.size())
        {
            char const ch = json[pos++];
            if (ch == '\\')
            {
                if (pos >= json.size()) return false;
                ++pos;
                continue;
            }
            if (ch == '"') return true;
        }
        return false;
    };
    auto parseInt32 = [&](size_t& pos, int32_t& out) noexcept -> bool {
        skipWs(pos);
        if (pos >= json.size()) return false;
        bool neg = false;
        if (json[pos] == '-')
        {
            neg = true;
            ++pos;
        }
        if (pos >= json.size() || json[pos] < '0' || json[pos] > '9') return false;
        int64_t val = 0;
        while (pos < json.size() && json[pos] >= '0' && json[pos] <= '9')
        {
            val = val * 10 + (json[pos] - '0');
            if (val > static_cast<int64_t>((std::numeric_limits<int32_t>::max)()) + 1)
            {
                return false;
            }
            ++pos;
        }
        if (neg)
        {
            val = -val;
        }
        if (val < (std::numeric_limits<int32_t>::min)() || val > (std::numeric_limits<int32_t>::max)())
        {
            return false;
        }
        out = static_cast<int32_t>(val);
        return true;
    };

    size_t pos = 0u;
    while (pos < json.size())
    {
        if (json[pos] == '"')
        {
            size_t const start = pos + 1u;
            if (!skipString(pos)) return std::nullopt;
            std::string_view const key = json.substr(start, (pos - 1u) - start);
            size_t afterKey = pos;
            skipWs(afterKey);
            if (afterKey < json.size() && json[afterKey] == ':' && key == "level")
            {
                pos = afterKey + 1u;
                skipWs(pos);
                if (pos >= json.size() || json[pos] != '{')
                {
                    return std::nullopt;
                }
                // Scan inside the "level" object up to its matching closing brace.
                int depth = 1;
                ++pos;
                while (pos < json.size() && depth > 0)
                {
                    char const ch = json[pos];
                    if (ch == '"')
                    {
                        size_t const kStart = pos + 1u;
                        if (!skipString(pos)) return std::nullopt;
                        if (depth == 1)
                        {
                            std::string_view const innerKey = json.substr(kStart, (pos - 1u) - kStart);
                            size_t colon = pos;
                            skipWs(colon);
                            if (colon < json.size() && json[colon] == ':' && innerKey == "targetRect")
                            {
                                size_t arr = colon + 1u;
                                skipWs(arr);
                                if (arr >= json.size() || json[arr] != '[') return std::nullopt;
                                ++arr;
                                std::array<int32_t, 4> rect{};
                                for (size_t i = 0u; i < 4u; ++i)
                                {
                                    if (!parseInt32(arr, rect[i])) return std::nullopt;
                                    skipWs(arr);
                                    if (i < 3u)
                                    {
                                        if (arr >= json.size() || json[arr] != ',') return std::nullopt;
                                        ++arr;
                                    }
                                }
                                skipWs(arr);
                                if (arr >= json.size() || json[arr] != ']') return std::nullopt;
                                if (rect[2] <= rect[0] || rect[3] <= rect[1]) return std::nullopt;
                                return rect;
                            }
                        }
                        continue;
                    }
                    if (ch == '{') ++depth;
                    else if (ch == '}') --depth;
                    ++pos;
                }
                return std::nullopt;
            }
            continue;
        }
        ++pos;
    }
    return std::nullopt;
}

class PreferencesBridge
{
public:
    static bool IsPreferencesCommand(std::string_view op) noexcept
    {
        return op.rfind("pref.", 0) == 0;
    }

    bool TryDispatchPreferencesCommand(const CommandJson& cmd, IHostBackend& backend) const
    {
        if (!IsPreferencesCommand(cmd.op))
        {
            return false;
        }
        return backend.DispatchPreferencesCommand(cmd);
    }

    std::function<bool(JsonWriter&, SnapshotTrimLevel)> BindSection(const PreferencesStateDto& state) const
    {
        return [&state](JsonWriter& w, SnapshotTrimLevel) {
            return SerializePreferencesSection(w, state);
        };
    }
};

class PreferencesController
{
public:
    static constexpr bool IsUpdateBusy(UpdatePhase phase) noexcept
    {
        return phase == UpdatePhase::Checking ||
               phase == UpdatePhase::Downloading ||
               phase == UpdatePhase::Verifying ||
               phase == UpdatePhase::Installing;
    }

    bool PresentLevel(
        std::string_view label,
        int value,
        bool volume,
        bool muted,
        bool calibrationActive,
        bool sessionLocked,
        bool hudEnabled,
        std::string_view detail = {},
        std::optional<std::array<int32_t, 4>> targetRect = std::nullopt)
    {
        if (calibrationActive || sessionLocked || !hudEnabled)
        {
            return false;
        }
        PreferenceLevelDto next{};
        next.label.assign(label);
        next.value = static_cast<uint32_t>(std::clamp(value, 0, 100));
        next.volume = volume;
        next.muted = muted;
        next.detail.assign(detail);
        next.targetRect = targetRect;
        level_ = next;
        lastState_.level = std::move(next);
        return true;
    }

    void DismissLevel() noexcept
    {
        level_.reset();
        lastState_.level.reset();
    }

    bool NotifyBanner(
        uint32_t kind,
        std::string_view title,
        std::string_view detail,
        uint32_t page,
        uint32_t screen,
        double nowUptimeSec,
        bool calibrationActive,
        bool sessionLocked,
        bool filesEnabled,
        bool devicesEnabled)
    {
        if (sessionLocked || (kind == 0u && !filesEnabled) || (kind == 1u && !devicesEnabled))
        {
            return false;
        }
        PreferenceBannerDto next{};
        next.kind = kind;
        next.title = detail::prefs::TruncateUtf8Scalars(title, kMaxBannerTitleScalars);
        next.detail = detail::prefs::TruncateUtf8Scalars(detail, kMaxBannerDetailScalars);
        next.page = page;
        next.screen = screen;

        if (calibrationActive)
        {
            deferredBanner_ = std::move(next);
            return false;
        }
        if (IsDuplicateBannerWithinWindow(next, nowUptimeSec))
        {
            return false;
        }
        banner_ = next;
        lastState_.banner = std::move(next);
        lastBannerUptimeSec_ = nowUptimeSec;
        hasLastBanner_ = true;
        return true;
    }

    bool FlushDeferredBanner(double nowUptimeSec, bool sessionLocked)
    {
        if (sessionLocked || !deferredBanner_.has_value())
        {
            return false;
        }
        PreferenceBannerDto next = std::move(*deferredBanner_);
        deferredBanner_.reset();
        if (IsDuplicateBannerWithinWindow(next, nowUptimeSec))
        {
            return false;
        }
        banner_ = next;
        lastState_.banner = std::move(next);
        lastBannerUptimeSec_ = nowUptimeSec;
        hasLastBanner_ = true;
        return true;
    }

    void DismissBanner() noexcept
    {
        banner_.reset();
        lastState_.banner.reset();
    }

    PreferencesStateDto BuildState(const PreferencesHostSnapshot& in, StableIdTable& ids)
    {
        PreferencesStateDto dto{};
        dto.login = in.login;
        dto.dock = false; // Windows has no Dock.
        dto.brightness = in.brightnessEnabled;
        dto.wheelReverse = in.wheelReverse;
        dto.trackpadReverse = in.trackpadReverse;
        dto.debug = in.debugLogging;
        dto.hud = in.hudEnabled;
        dto.files = in.filesNoticeEnabled;
        dto.devices = in.devicesNoticeEnabled;
        dto.approval = in.approval;
        dto.loginError = in.loginError;
        dto.inputService = in.inputService;
        dto.bluetooth = in.bluetoothRadioReady;
        dto.network = in.firewallAllowed ? "已放行" : (in.firewallChecking ? "检测中" : "需要放行");
        dto.tap = in.brightnessHookActive;
        dto.version = in.version;
        dto.size = in.logSizeText;
        dto.feedback = in.feedback;
        dto.brightnessUpKey = in.recordingBrightnessUp ? kRecordingHotkeyHint : in.brightnessUpKey;
        dto.brightnessDownKey = in.recordingBrightnessDown ? kRecordingHotkeyHint : in.brightnessDownKey;

        detail::prefs::FormatUpdateState(in.update, dto.update, dto.action);
        lastUpdatePhase_ = in.update.phase;

        std::unordered_map<uint32_t, std::string> nextTargets;
        std::unordered_set<std::string> seenKeys;
        auto addTarget = [&](std::string targetKey, std::string label) -> uint32_t {
            if (!seenKeys.insert(targetKey).second)
            {
                return 0u;
            }
            uint32_t const id = ids.Intern("target:" + targetKey);
            if (id == 0u)
            {
                return 0u;
            }
            dto.targets.push_back(PreferenceTargetDto{ id, std::move(label) });
            nextTargets.emplace(id, std::move(targetKey));
            return id;
        };

        uint32_t const cursorId = addTarget("cursor", "跟随鼠标");
        (void)addTarget("selected", "跟随面板");
        (void)addTarget("all", "全部在线屏");
        for (const auto& mt : in.monitorTargets)
        {
            if (mt.stableKey.empty())
            {
                continue;
            }
            std::string label = mt.label.empty() ? mt.stableKey : mt.label;
            (void)addTarget("monitor:" + mt.stableKey, std::move(label));
        }

        dto.selected = cursorId;
        if (!in.selectedBrightnessTargetKey.empty())
        {
            for (const auto& [id, key] : nextTargets)
            {
                if (key == in.selectedBrightnessTargetKey)
                {
                    dto.selected = id;
                    break;
                }
            }
        }
        targetKeyById_ = std::move(nextTargets);

        dto.level = level_;
        dto.banner = banner_;
        if (in.engine.has_value())
        {
            dto.engine = detail::prefs::BuildEngineDiagnostics(*in.engine);
        }

        lastState_ = dto;
        return dto;
    }

    std::string HandleCommand(const CommandJson& cmd, IPreferencesBackend& backend)
    {
        if (!PreferencesBridge::IsPreferencesCommand(cmd.op))
        {
            return "denied";
        }
        const std::string_view op = std::string_view(cmd.op).substr(5u);
        if (op.empty() || op == "dock")
        {
            return "denied";
        }

        if (op == "login")
        {
            if (cmd.value > 1u) return "denied";
            return backend.SetLaunchAtLogin(cmd.value == 1u) ? "ok" : "denied";
        }
        if (op == "brightness")
        {
            if (cmd.value > 1u) return "denied";
            return backend.SetCaptureBrightnessKeys(cmd.value == 1u) ? "ok" : "denied";
        }
        if (op == "wheelReverse" || op == "trackpadReverse")
        {
            if (cmd.value > 1u) return "denied";
            return backend.SetScrollReverse(op == "trackpadReverse", cmd.value == 1u) ? "ok" : "denied";
        }
        if (op == "hud")
        {
            if (cmd.value > 1u) return "denied";
            return backend.SetHudEnabled(cmd.value == 1u) ? "ok" : "denied";
        }
        if (op == "files")
        {
            if (cmd.value > 1u) return "denied";
            return backend.SetFilesNoticeEnabled(cmd.value == 1u) ? "ok" : "denied";
        }
        if (op == "devices")
        {
            if (cmd.value > 1u) return "denied";
            return backend.SetDevicesNoticeEnabled(cmd.value == 1u) ? "ok" : "denied";
        }
        if (op == "debug")
        {
            if (cmd.value > 1u) return "denied";
            return backend.SetDebugLogging(cmd.value == 1u) ? "ok" : "denied";
        }
        if (op == "target")
        {
            auto it = targetKeyById_.find(cmd.value);
            if (it == targetKeyById_.end())
            {
                return "denied";
            }
            return backend.SetBrightnessTarget(it->second) ? "ok" : "denied";
        }

        // All remaining pref.* operations are parameterless triggers (value must be 0).
        if (cmd.value != 0u)
        {
            return "denied";
        }
        if (op == "refresh")
        {
            return backend.RefreshSystemStatus() ? "ok" : "denied";
        }
        if (op == "approval")
        {
            return backend.OpenStartupSettings() ? "ok" : "denied";
        }
        if (op == "recordBrightnessUp")
        {
            return backend.RecordBrightnessHotkey(true, cmd.text) ? "ok" : "denied";
        }
        if (op == "clearBrightnessUp")
        {
            return backend.ClearBrightnessHotkey(true) ? "ok" : "denied";
        }
        if (op == "recordBrightnessDown")
        {
            return backend.RecordBrightnessHotkey(false, cmd.text) ? "ok" : "denied";
        }
        if (op == "clearBrightnessDown")
        {
            return backend.ClearBrightnessHotkey(false) ? "ok" : "denied";
        }
        if (op == "access")
        {
            // Ignore stale clicks after a successful update or while UAC is pending.
            if (lastState_.inputService.actionLabel.empty()) return "denied";
            return backend.ConfigureInputServiceAccess() ? "ok" : "denied";
        }
        if (op == "bluetooth")
        {
            return backend.OpenBluetoothSettings() ? "ok" : "denied";
        }
        if (op == "network")
        {
            return backend.AllowFirewallRules() ? "ok" : "denied";
        }
        if (op == "logs")
        {
            return backend.OpenLogsFolder() ? "ok" : "denied";
        }
        if (op == "export")
        {
            return backend.ExportCombinedLog(cmd.text) ? "ok" : "denied";
        }
        if (op == "clear")
        {
            return backend.ClearLogs() ? "ok" : "denied";
        }
        if (op == "check")
        {
            if (IsUpdateBusy(lastUpdatePhase_))
            {
                return "denied";
            }
            return backend.CheckForUpdates() ? "ok" : "denied";
        }
        if (op == "install")
        {
            if (lastUpdatePhase_ != UpdatePhase::Available)
            {
                return "denied";
            }
            return backend.InstallAvailableUpdate() ? "ok" : "denied";
        }
        if (op == "cancel")
        {
            if (lastUpdatePhase_ != UpdatePhase::Downloading)
            {
                return "denied";
            }
            return backend.CancelUpdateDownload() ? "ok" : "denied";
        }
        if (op == "preview")
        {
            DismissLevel();
            return backend.PreviewHud() ? "ok" : "denied";
        }
        if (op == "test")
        {
            DismissBanner();
            return backend.PreviewNotice() ? "ok" : "denied";
        }
        return "denied";
    }

    std::function<bool(JsonWriter&, SnapshotTrimLevel)> BindLastState() const
    {
        return [this](JsonWriter& w, SnapshotTrimLevel) {
            return SerializePreferencesSection(w, lastState_);
        };
    }

    const std::optional<PreferenceLevelDto>& ActiveLevel() const noexcept { return level_; }
    const std::optional<PreferenceBannerDto>& ActiveBanner() const noexcept { return banner_; }
    const std::optional<PreferenceBannerDto>& DeferredBanner() const noexcept { return deferredBanner_; }
    const PreferencesStateDto& LastState() const noexcept { return lastState_; }
    UpdatePhase LastUpdatePhase() const noexcept { return lastUpdatePhase_; }

    std::optional<std::string_view> FindBrightnessTargetKey(uint32_t targetId) const noexcept
    {
        auto it = targetKeyById_.find(targetId);
        return it == targetKeyById_.end() ? std::nullopt : std::optional<std::string_view>(it->second);
    }

private:
    bool IsDuplicateBannerWithinWindow(const PreferenceBannerDto& next, double nowUptimeSec) const noexcept
    {
        if (!hasLastBanner_ || !banner_.has_value() || !(*banner_ == next))
        {
            return false;
        }
        if (!std::isfinite(nowUptimeSec) || !std::isfinite(lastBannerUptimeSec_))
        {
            return false;
        }
        double const delta = nowUptimeSec - lastBannerUptimeSec_;
        return delta >= 0.0 && delta < kBannerDedupeWindowSec;
    }

    std::optional<PreferenceLevelDto> level_;
    std::optional<PreferenceBannerDto> banner_;
    std::optional<PreferenceBannerDto> deferredBanner_;
    bool hasLastBanner_{ false };
    double lastBannerUptimeSec_{ 0.0 };
    UpdatePhase lastUpdatePhase_{ UpdatePhase::Idle };
    std::unordered_map<uint32_t, std::string> targetKeyById_;
    PreferencesStateDto lastState_;
};

} // namespace MiDisplay::GpuiIpc
