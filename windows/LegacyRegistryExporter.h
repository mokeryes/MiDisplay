#pragma once

// MiDisplay Legacy Windows Registry Exporter & GpuiPreferences Bitfield Codec (Spec §2.5).
//
// Guarantees:
// 1. Strictly READ-ONLY against HKCU\Software\Wuhan\MiDisplay (and fallback MonitorSwitch)
//    and HKCU\Software\Microsoft\Windows\CurrentVersion\Run\MiDisplay so downgrade rollback
//    is 100% preserved.
// 2. Exports ALL Spec §2.5 keys into a structured UTF-8 JSON snapshot ready for midisplay-control
//    3-tier migration (config.toml + state.json + secrets.json).
// 3. Supports explicit secret redaction (includeSecrets = false) per Spec §4.3.
// 4. Pure C++20 with injectable ILegacyRegistrySource for cross-platform unit testing.

#include "BleProtocol.h"
#include "Config.h"
#include "DdcProtocol.h"
#include "HotkeyConfig.h"
#include "PeerProtocol.h"
#include "SoftKvmProtocol.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Config
{
    // Exact bitfield layout matching ui-gpui/src/model.rs (prefs() / Action::Restore).
    // Packed into REG_DWORD HKCU\Software\Wuhan\MiDisplay\GpuiPreferences (values < 16384).
    struct GpuiPreferencesBits
    {
        uint32_t embossDepth{ 50u };       // bits 0..6 (clamped 0..100)
        bool soft{ false };                // bit 7: true="soft", false="glass"
        bool dark{ false };                // bit 8: true="dark", false="light"
        bool showPictureControls{ true };  // bit 9  (modules bit 0)
        bool showAudioMixer{ true };       // bit 10 (modules bit 1)
        bool showDisplayPower{ true };     // bit 11 (modules bit 2)
        bool showTopologyRebuild{ true };  // bit 12 (modules bit 3)
        bool reducedMotion{ false };       // bit 13 (flags bit 12 << 1)

        bool operator==(GpuiPreferencesBits const&) const = default;
    };

    inline constexpr uint32_t kMaxValidGpuiPreferencesRaw = 16383u;

    inline uint32_t EncodeGpuiPreferences(GpuiPreferencesBits const& bits) noexcept
    {
        uint32_t const depth = std::min<uint32_t>(bits.embossDepth, 100u);
        uint32_t const modules =
            (bits.showPictureControls ? 1u : 0u)
            | (bits.showAudioMixer ? 2u : 0u)
            | (bits.showDisplayPower ? 4u : 0u)
            | (bits.showTopologyRebuild ? 8u : 0u);
        return depth
            | (bits.soft ? (1u << 7) : 0u)
            | (bits.dark ? (1u << 8) : 0u)
            | (modules << 9)
            | (bits.reducedMotion ? (1u << 13) : 0u);
    }

    inline std::optional<GpuiPreferencesBits> DecodeGpuiPreferences(uint32_t raw) noexcept
    {
        if (raw > kMaxValidGpuiPreferencesRaw)
        {
            return std::nullopt;
        }
        GpuiPreferencesBits bits{};
        bits.embossDepth = std::min<uint32_t>(raw & 0x7Fu, 100u);
        bits.soft = (raw & (1u << 7)) != 0u;
        bits.dark = (raw & (1u << 8)) != 0u;
        uint32_t const modules = (raw >> 9) & 0x0Fu;
        bits.showPictureControls = (modules & 1u) != 0u;
        bits.showAudioMixer = (modules & 2u) != 0u;
        bits.showDisplayPower = (modules & 4u) != 0u;
        bits.showTopologyRebuild = (modules & 8u) != 0u;
        bits.reducedMotion = (raw & (1u << 13)) != 0u;
        return bits;
    }

    // Abstract strictly read-only source for HKCU legacy keys (Win32 implementation + mock test implementation).
    class ILegacyRegistrySource
    {
    public:
        virtual ~ILegacyRegistrySource() = default;
        virtual std::optional<std::string> ReadStringUtf8(std::string_view keyName) const = 0;
        virtual std::optional<uint32_t> ReadDword(std::string_view keyName) const = 0;
        // Enumerate all string values matching prefix (e.g. "CrossMouseSpeed.").
        virtual std::map<std::string, std::string> ReadStringsWithPrefixUtf8(std::string_view prefix) const = 0;
        // Read HKCU\Software\Microsoft\Windows\CurrentVersion\Run\MiDisplay (non-empty => launch_at_login = true).
        virtual std::optional<bool> ReadLaunchAtLogin() const = 0;
    };

    // In-memory mock source for deterministic cross-platform unit tests.
    class InMemoryLegacyRegistrySource final : public ILegacyRegistrySource
    {
    public:
        std::map<std::string, std::string> strings;
        std::map<std::string, uint32_t> dwords;
        std::optional<bool> launchAtLogin;

        std::optional<std::string> ReadStringUtf8(std::string_view keyName) const override
        {
            auto it = strings.find(std::string(keyName));
            if (it == strings.end() || it->second.empty()) return std::nullopt;
            return it->second;
        }

        std::optional<uint32_t> ReadDword(std::string_view keyName) const override
        {
            auto it = dwords.find(std::string(keyName));
            if (it == dwords.end()) return std::nullopt;
            return it->second;
        }

        std::map<std::string, std::string> ReadStringsWithPrefixUtf8(std::string_view prefix) const override
        {
            std::map<std::string, std::string> out;
            for (auto const& [k, v] : strings)
            {
                if (k.size() >= prefix.size() && k.compare(0, prefix.size(), prefix) == 0 && !v.empty())
                {
                    out.emplace(k, v);
                }
            }
            return out;
        }

        std::optional<bool> ReadLaunchAtLogin() const override
        {
            return launchAtLogin;
        }
    };

    struct LegacyCrossMouseSpeedEntry
    {
        std::string localHostId;
        std::string peerHostId;
        double scale{ 1.0 };
        int64_t updatedAtMs{ 0 };
        std::string author;
    };

    // Complete read-only capture of ALL Spec §2.5 Windows Registry keys.
    struct LegacyRegistrySnapshot
    {
        bool hasLegacyData{ false };
        size_t presentKeyCount{ 0u };

        // Smart & external displays
        std::optional<std::string> monitorsJson;
        std::optional<std::string> legacyDeviceAddress;
        std::optional<std::string> legacyAdbAddress;
        std::optional<std::string> selectedMonitorId;
        std::optional<std::string> hostId;
        std::optional<std::string> externalDisplaysJson;
        std::optional<std::string> displayAliasesJson;
        std::optional<std::string> portHostOverridesJson;
        std::optional<std::string> manualDiagonalInchesRaw;
        std::optional<std::string> forceAlphaOverlayKeysRaw;
        std::optional<bool> offHostAutoDisconnectEnabled;
        std::optional<bool> syncInputSwitch;

        // Layout & PeerLink
        std::optional<std::string> peerLinkJson;
        std::optional<std::string> trustedPeerSlotsRaw;
        std::optional<bool> localSeamWarpEnabled;

        // Hotkeys & Soft KVM
        std::optional<std::string> hotkeysJson;
        std::optional<bool> captureVolumeKeys;
        std::optional<bool> gpuiBrightnessKeysEnabled;
        std::optional<std::string> softKvmJson;
        std::map<std::string, std::string> crossMouseSpeedRaw;
        std::optional<bool> kvmEngineV3Enabled;

        // Clipboard
        std::optional<bool> clipboardSyncEnabled;
        std::optional<std::string> defaultPasteDirectory;

        // Audio
        std::optional<uint32_t> audioVolumeRoutingMode;
        std::optional<bool> autoSpeakerAec;
        std::optional<uint32_t> audioRouterViewMode;
        std::optional<bool> audioRouterExpanded;
        std::optional<bool> audioMicExpanded;
        std::optional<int32_t> audioExpandedColumn;
        std::optional<std::string> audioFocusedOutputId;
        std::optional<std::string> audioEndpointAcousticOffsetsRaw;

        // UI & Panel visibility
        std::optional<uint32_t> gpuiPreferencesRaw;
        std::optional<bool> gpuiHudEnabled;
        std::optional<bool> gpuiFilesNoticeEnabled;
        std::optional<bool> gpuiDevicesNoticeEnabled;
        std::optional<bool> showMonitorVolumeOsd;
        std::optional<bool> showPictureControlsInPanel;
        std::optional<bool> showDisplayCardInPanel;
        std::optional<bool> showAudioMixerInPanel;

        // Daemon & diagnostics
        std::optional<bool> debugLogging;
        std::optional<bool> launchAtLogin;

        // Recovery WALs & first-run flags
        std::optional<bool> firstRunSystemAuthPrompted;
        std::optional<std::string> audioMuteRecoveryRaw;
        std::optional<std::string> audioSessionMuteRecoveryRaw;
        std::optional<std::string> audioDefaultRenderRecoveryUid;
    };

    namespace LegacyExportDetail
    {
        inline std::string TrimUtf8(std::string_view sv)
        {
            size_t b = 0;
            size_t e = sv.size();
            while (b < e && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r' || sv[b] == '\n')) ++b;
            while (e > b && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n')) --e;
            return std::string(sv.substr(b, e - b));
        }

        inline std::optional<bool> DwordToBool(std::optional<uint32_t> v) noexcept
        {
            if (!v.has_value()) return std::nullopt;
            return *v != 0u;
        }

        inline std::map<std::string, double> ParseTabNumberMapUtf8(
            std::string_view raw,
            double minVal,
            double maxVal)
        {
            std::map<std::string, double> out;
            size_t pos = 0;
            while (pos < raw.size())
            {
                size_t const nl = raw.find('\n', pos);
                std::string_view line = (nl == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
                pos = (nl == std::string_view::npos) ? raw.size() : nl + 1u;
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1u);
                size_t const tab = line.find('\t');
                if (tab == std::string_view::npos || tab == 0u || tab + 1u >= line.size()) continue;
                std::string key = TrimUtf8(line.substr(0u, tab));
                std::string valStr = TrimUtf8(line.substr(tab + 1u));
                if (key.empty() || valStr.empty()) continue;
                try
                {
                    double const num = std::stod(valStr);
                    if (std::isfinite(num) && num >= minVal && num <= maxVal)
                    {
                        out[std::move(key)] = num;
                    }
                }
                catch (...)
                {
                }
            }
            return out;
        }

        inline std::vector<std::string> ParseNewlineListUtf8(std::string_view raw)
        {
            std::vector<std::string> out;
            size_t pos = 0;
            while (pos < raw.size())
            {
                size_t const nl = raw.find('\n', pos);
                std::string_view line = (nl == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
                pos = (nl == std::string_view::npos) ? raw.size() : nl + 1u;
                std::string trimmed = TrimUtf8(line);
                if (!trimmed.empty()) out.push_back(std::move(trimmed));
            }
            return out;
        }

        inline std::vector<TrustedPeerSlot> ParseTrustedPeerSlotsUtf8(std::string_view raw)
        {
            std::vector<TrustedPeerSlot> out;
            size_t pos = 0;
            while (pos < raw.size())
            {
                size_t const nl = raw.find('\n', pos);
                std::string_view line = (nl == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
                pos = (nl == std::string_view::npos) ? raw.size() : nl + 1u;
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1u);
                if (line.empty()) continue;

                std::vector<std::string> cols;
                size_t cPos = 0;
                while (cPos <= line.size())
                {
                    size_t const tab = line.find('\t', cPos);
                    if (tab == std::string_view::npos)
                    {
                        cols.emplace_back(line.substr(cPos));
                        break;
                    }
                    cols.emplace_back(line.substr(cPos, tab - cPos));
                    cPos = tab + 1u;
                }
                if (cols.size() >= 3u && !cols[0].empty())
                {
                    TrustedPeerSlot slot{};
                    slot.hostId = cols[0];
                    slot.hostName = cols[1];
                    slot.os = cols[2];
                    if (cols.size() >= 4u) slot.lastIp = cols[3];
                    out.push_back(std::move(slot));
                }
            }
            return out;
        }

        inline std::optional<LegacyCrossMouseSpeedEntry> ParseCrossMouseSpeedKeyAndValue(
            std::string_view regKeyName,
            std::string_view jsonText)
        {
            constexpr std::string_view kPrefix = "CrossMouseSpeed.";
            if (regKeyName.size() <= kPrefix.size() || regKeyName.compare(0, kPrefix.size(), kPrefix) != 0)
            {
                return std::nullopt;
            }
            std::string_view const suffix = regKeyName.substr(kPrefix.size());
            size_t const dot = suffix.find('.');
            if (dot == std::string_view::npos || dot == 0u || dot + 1u >= suffix.size())
            {
                return std::nullopt;
            }
            auto localBytes = PeerProtocol::HexToBytes(suffix.substr(0u, dot));
            auto peerBytes = PeerProtocol::HexToBytes(suffix.substr(dot + 1u));
            if (!localBytes || localBytes->empty() || !peerBytes || peerBytes->empty())
            {
                return std::nullopt;
            }
            auto parsed = PeerProtocol::Json::Parse(jsonText);
            if (!parsed || !parsed->IsObject()) return std::nullopt;
            auto speed = PeerProtocol::ParseCrossMouseSpeed(*parsed);
            if (!speed || speed->percent < 25u || speed->percent > 200u) return std::nullopt;

            LegacyCrossMouseSpeedEntry entry{};
            entry.localHostId.assign(reinterpret_cast<char const*>(localBytes->data()), localBytes->size());
            entry.peerHostId.assign(reinterpret_cast<char const*>(peerBytes->data()), peerBytes->size());
            entry.scale = static_cast<double>(speed->percent) / 100.0;
            entry.updatedAtMs = speed->updatedAtMs;
            entry.author = speed->updatedBy;
            return entry;
        }

        inline std::string ExpandedColumnToName(int32_t col)
        {
            switch (col)
            {
            case -1: return "";
            case 0: return "mic";
            case 1: return "hosts";
            case 2: return "outputs";
            default: return "mic";
            }
        }

        inline std::string RouterViewModeToName(uint32_t mode)
        {
            switch (mode)
            {
            case 1u: return "matrix";
            case 2u: return "dial";
            default: return "tape";
            }
        }

        inline std::string ToLowerAsciiLocal(std::string_view sv)
        {
            std::string out(sv);
            for (char& ch : out)
            {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            return out;
        }

        inline bool IsSensitivePeerJsonKey(std::string_view key)
        {
            std::string const lower = ToLowerAsciiLocal(key);
            return lower == "localidprivhex"
                || lower.find("privhex") != std::string::npos
                || lower.find("privatekey") != std::string::npos
                || lower.find("private_key") != std::string::npos
                || lower.find("secret") != std::string::npos
                || lower.find("token") != std::string::npos;
        }

        // Redact sensitive secret fields from a parsed PeerLinkJson value when includeSecrets == false,
        // recursing through both objects and arrays (Spec §4.3).
        inline PeerProtocol::Json::Value SanitizePeerLinkValue(
            PeerProtocol::Json::Value const& val,
            bool includeSecrets)
        {
            if (includeSecrets) return val;
            if (auto const* arr = val.AsArray())
            {
                PeerProtocol::Json::Array outArr;
                outArr.reserve(arr->size());
                for (auto const& item : *arr)
                {
                    outArr.push_back(SanitizePeerLinkValue(item, false));
                }
                return PeerProtocol::Json::Value(std::move(outArr));
            }
            auto const* obj = val.AsObject();
            if (!obj) return val;
            PeerProtocol::Json::Object copy;
            for (auto const& [k, v] : *obj)
            {
                if (IsSensitivePeerJsonKey(k))
                {
                    bool const present = v.IsString() ? !v.AsString().empty() : !v.IsNull();
                    copy["has_" + k] = PeerProtocol::Json::Value(present);
                    continue;
                }
                copy[k] = SanitizePeerLinkValue(v, false);
            }
            return PeerProtocol::Json::Value(std::move(copy));
        }
    } // namespace LegacyExportDetail

    inline LegacyRegistrySnapshot ReadLegacyRegistrySnapshot(ILegacyRegistrySource const& src)
    {
        LegacyRegistrySnapshot snap{};
        auto track = [&](auto const& opt) {
            if (opt.has_value())
            {
                ++snap.presentKeyCount;
                snap.hasLegacyData = true;
            }
        };

        snap.monitorsJson = src.ReadStringUtf8("Monitors"); track(snap.monitorsJson);
        snap.legacyDeviceAddress = src.ReadStringUtf8("DeviceAddress"); track(snap.legacyDeviceAddress);
        snap.legacyAdbAddress = src.ReadStringUtf8("AdbAddress"); track(snap.legacyAdbAddress);
        snap.selectedMonitorId = src.ReadStringUtf8("SelectedMonitorId"); track(snap.selectedMonitorId);
        snap.hostId = src.ReadStringUtf8("HostId"); track(snap.hostId);
        snap.externalDisplaysJson = src.ReadStringUtf8("ExternalDisplaysJson"); track(snap.externalDisplaysJson);
        snap.displayAliasesJson = src.ReadStringUtf8("DisplayAliasesJson"); track(snap.displayAliasesJson);
        snap.portHostOverridesJson = src.ReadStringUtf8("PortHostOverridesJson"); track(snap.portHostOverridesJson);
        snap.manualDiagonalInchesRaw = src.ReadStringUtf8("ManualDiagonalInchesMap"); track(snap.manualDiagonalInchesRaw);
        snap.forceAlphaOverlayKeysRaw = src.ReadStringUtf8("ForceAlphaOverlayKeys"); track(snap.forceAlphaOverlayKeysRaw);
        snap.offHostAutoDisconnectEnabled = LegacyExportDetail::DwordToBool(src.ReadDword("OffHostAutoDisconnectEnabled")); track(snap.offHostAutoDisconnectEnabled);
        snap.syncInputSwitch = LegacyExportDetail::DwordToBool(src.ReadDword("SyncInputSwitch")); track(snap.syncInputSwitch);

        snap.peerLinkJson = src.ReadStringUtf8("PeerLinkJson"); track(snap.peerLinkJson);
        snap.trustedPeerSlotsRaw = src.ReadStringUtf8("TrustedPeerSlots"); track(snap.trustedPeerSlotsRaw);
        snap.localSeamWarpEnabled = LegacyExportDetail::DwordToBool(src.ReadDword("LocalSeamWarpEnabled")); track(snap.localSeamWarpEnabled);

        snap.hotkeysJson = src.ReadStringUtf8("HotkeysJson"); track(snap.hotkeysJson);
        snap.captureVolumeKeys = LegacyExportDetail::DwordToBool(src.ReadDword("CaptureVolumeKeys")); track(snap.captureVolumeKeys);
        snap.gpuiBrightnessKeysEnabled = LegacyExportDetail::DwordToBool(src.ReadDword("GpuiBrightnessKeysEnabled")); track(snap.gpuiBrightnessKeysEnabled);
        snap.softKvmJson = src.ReadStringUtf8("SoftKvmJson"); track(snap.softKvmJson);
        snap.crossMouseSpeedRaw = src.ReadStringsWithPrefixUtf8("CrossMouseSpeed.");
        if (!snap.crossMouseSpeedRaw.empty())
        {
            snap.presentKeyCount += snap.crossMouseSpeedRaw.size();
            snap.hasLegacyData = true;
        }
        snap.kvmEngineV3Enabled = LegacyExportDetail::DwordToBool(src.ReadDword("KvmEngineV3Enabled")); track(snap.kvmEngineV3Enabled);

        snap.clipboardSyncEnabled = LegacyExportDetail::DwordToBool(src.ReadDword("ClipboardSyncEnabled")); track(snap.clipboardSyncEnabled);
        snap.defaultPasteDirectory = src.ReadStringUtf8("DefaultPasteDirectory"); track(snap.defaultPasteDirectory);

        snap.audioVolumeRoutingMode = src.ReadDword("AudioVolumeRoutingMode"); track(snap.audioVolumeRoutingMode);
        snap.autoSpeakerAec = LegacyExportDetail::DwordToBool(src.ReadDword("AutoSpeakerAec")); track(snap.autoSpeakerAec);
        snap.audioRouterViewMode = src.ReadDword("AudioRouterViewMode"); track(snap.audioRouterViewMode);
        snap.audioRouterExpanded = LegacyExportDetail::DwordToBool(src.ReadDword("AudioRouterExpanded")); track(snap.audioRouterExpanded);
        snap.audioMicExpanded = LegacyExportDetail::DwordToBool(src.ReadDword("AudioMicExpanded")); track(snap.audioMicExpanded);
        if (auto rawCol = src.ReadDword("AudioExpandedColumn"))
        {
            snap.audioExpandedColumn = static_cast<int32_t>(*rawCol);
            track(snap.audioExpandedColumn);
        }
        snap.audioFocusedOutputId = src.ReadStringUtf8("AudioFocusedOutputId"); track(snap.audioFocusedOutputId);
        snap.audioEndpointAcousticOffsetsRaw = src.ReadStringUtf8("AudioEndpointAcousticOffsets"); track(snap.audioEndpointAcousticOffsetsRaw);

        snap.gpuiPreferencesRaw = src.ReadDword("GpuiPreferences"); track(snap.gpuiPreferencesRaw);
        snap.gpuiHudEnabled = LegacyExportDetail::DwordToBool(src.ReadDword("GpuiHudEnabled")); track(snap.gpuiHudEnabled);
        snap.gpuiFilesNoticeEnabled = LegacyExportDetail::DwordToBool(src.ReadDword("GpuiFilesNoticeEnabled")); track(snap.gpuiFilesNoticeEnabled);
        snap.gpuiDevicesNoticeEnabled = LegacyExportDetail::DwordToBool(src.ReadDword("GpuiDevicesNoticeEnabled")); track(snap.gpuiDevicesNoticeEnabled);
        snap.showMonitorVolumeOsd = LegacyExportDetail::DwordToBool(src.ReadDword("ShowMonitorVolumeOsd")); track(snap.showMonitorVolumeOsd);
        snap.showPictureControlsInPanel = LegacyExportDetail::DwordToBool(src.ReadDword("ShowPictureControlsInPanel")); track(snap.showPictureControlsInPanel);
        snap.showDisplayCardInPanel = LegacyExportDetail::DwordToBool(src.ReadDword("ShowDisplayCardInPanel")); track(snap.showDisplayCardInPanel);
        snap.showAudioMixerInPanel = LegacyExportDetail::DwordToBool(src.ReadDword("ShowAudioMixerInPanel")); track(snap.showAudioMixerInPanel);

        snap.debugLogging = LegacyExportDetail::DwordToBool(src.ReadDword("DebugLogging")); track(snap.debugLogging);
        snap.launchAtLogin = src.ReadLaunchAtLogin();
        if (snap.launchAtLogin.has_value() && *snap.launchAtLogin)
        {
            ++snap.presentKeyCount;
            snap.hasLegacyData = true;
        }

        snap.firstRunSystemAuthPrompted = LegacyExportDetail::DwordToBool(src.ReadDword("FirstRunSystemAuthPrompted")); track(snap.firstRunSystemAuthPrompted);
        snap.audioMuteRecoveryRaw = src.ReadStringUtf8("AudioMuteRecovery"); track(snap.audioMuteRecoveryRaw);
        snap.audioSessionMuteRecoveryRaw = src.ReadStringUtf8("AudioSessionMuteRecovery"); track(snap.audioSessionMuteRecoveryRaw);
        snap.audioDefaultRenderRecoveryUid = src.ReadStringUtf8("AudioDefaultRenderRecoveryUid"); track(snap.audioDefaultRenderRecoveryUid);

        return snap;
    }

    // Build clean UTF-8 JSON export covering every §2.5 key, structured into both raw registry keys
    // and normalized 3-tier migration sections (config / state / secrets).
    inline PeerProtocol::Json::Value BuildLegacyRegistryExportValue(
        LegacyRegistrySnapshot const& snap,
        bool includeSecrets = true)
    {
        using PeerProtocol::Json::Array;
        using PeerProtocol::Json::Object;
        using PeerProtocol::Json::Value;

        Object root;
        root["schema_version"] = Value(1);
        root["source"] = Value("windows_registry");
        root["registry_path"] = Value("HKCU\\Software\\Wuhan\\MiDisplay");
        root["read_only_preserved"] = Value(true);
        root["has_legacy_data"] = Value(snap.hasLegacyData);
        root["exported_key_count"] = Value(static_cast<int64_t>(snap.presentKeyCount));

        // 1. Canonical Registry key map (for lossless migration by midisplay-control)
        Object reg;
        Object secrets;
        Object bleTokens;

        // Monitors + legacy single DeviceAddress / AdbAddress fallback
        std::vector<BleProtocol::MonitorProfileData> parsedMonitors;
        if (snap.monitorsJson.has_value())
        {
            if (auto parsed = BleProtocol::DeserializeMonitorProfilesJson(*snap.monitorsJson))
            {
                parsedMonitors = std::move(*parsed);
            }
        }
        if (parsedMonitors.empty() && (snap.legacyDeviceAddress.has_value() || snap.legacyAdbAddress.has_value()))
        {
            parsedMonitors = BleProtocol::MigrateLegacySingleMonitor(
                snap.legacyDeviceAddress ? std::optional<std::string_view>(*snap.legacyDeviceAddress) : std::nullopt,
                snap.legacyAdbAddress ? std::optional<std::string_view>(*snap.legacyAdbAddress) : std::nullopt,
                "legacy-default-monitor");
        }

        if (!parsedMonitors.empty())
        {
            Array monitorsArr;
            for (auto const& m : parsedMonitors)
            {
                Object mo;
                mo["id"] = Value(m.id);
                mo["name"] = Value(m.name);
                mo["linked_display_id"] = Value(m.linkedDisplayKey);
                mo["manual_display_override"] = Value(m.manualDisplayOverride);
                if (m.lastKnownLocalPort.has_value())
                {
                    mo["last_known_local_port"] = Value(*m.lastKnownLocalPort);
                }

                Object adbObj;
                adbObj["enabled"] = Value(m.adbEnabled);
                adbObj["address"] = Value(m.adbAddress);
                mo["adb"] = Value(std::move(adbObj));

                Object bleObj;
                bleObj["enabled"] = Value(m.bleEnabled);
                bleObj["device_id"] = Value(m.bleDeviceId);
                bleObj["peripheral_id"] = Value(m.bleAddress);
                bool const hasToken = !m.bleToken.empty();
                bleObj["has_token"] = Value(hasToken);
                if (includeSecrets && hasToken)
                {
                    bleTokens[m.id] = Value(m.bleToken);
                }
                mo["ble"] = Value(std::move(bleObj));
                monitorsArr.push_back(Value(std::move(mo)));
            }
            reg["Monitors"] = Value(std::move(monitorsArr));
        }
        if (snap.legacyDeviceAddress.has_value()) reg["DeviceAddress"] = Value(*snap.legacyDeviceAddress);
        if (snap.legacyAdbAddress.has_value()) reg["AdbAddress"] = Value(*snap.legacyAdbAddress);
        if (snap.selectedMonitorId.has_value()) reg["SelectedMonitorId"] = Value(*snap.selectedMonitorId);
        if (snap.hostId.has_value()) reg["HostId"] = Value(*snap.hostId);

        if (snap.externalDisplaysJson.has_value())
        {
            if (auto parsed = PeerProtocol::Json::Parse(*snap.externalDisplaysJson))
            {
                reg["ExternalDisplaysJson"] = std::move(*parsed);
            }
        }
        if (snap.displayAliasesJson.has_value())
        {
            if (auto parsed = PeerProtocol::Json::Parse(*snap.displayAliasesJson))
            {
                reg["DisplayAliasesJson"] = std::move(*parsed);
            }
        }
        if (snap.portHostOverridesJson.has_value())
        {
            if (auto parsed = PeerProtocol::Json::Parse(*snap.portHostOverridesJson))
            {
                reg["PortHostOverridesJson"] = std::move(*parsed);
            }
        }
        if (snap.manualDiagonalInchesRaw.has_value())
        {
            auto diagMap = LegacyExportDetail::ParseTabNumberMapUtf8(*snap.manualDiagonalInchesRaw, 5.0, 200.0);
            Object diagObj;
            for (auto const& [k, v] : diagMap) diagObj[k] = Value(v);
            reg["ManualDiagonalInchesMap"] = Value(std::move(diagObj));
        }
        if (snap.forceAlphaOverlayKeysRaw.has_value())
        {
            Array alphaArr;
            for (auto const& k : LegacyExportDetail::ParseNewlineListUtf8(*snap.forceAlphaOverlayKeysRaw))
            {
                alphaArr.push_back(Value(k));
            }
            reg["ForceAlphaOverlayKeys"] = Value(std::move(alphaArr));
        }
        if (snap.offHostAutoDisconnectEnabled.has_value())
            reg["OffHostAutoDisconnectEnabled"] = Value(*snap.offHostAutoDisconnectEnabled);
        if (snap.syncInputSwitch.has_value())
            reg["SyncInputSwitch"] = Value(*snap.syncInputSwitch);

        if (snap.peerLinkJson.has_value())
        {
            if (auto parsed = PeerProtocol::Json::Parse(*snap.peerLinkJson))
            {
                reg["PeerLinkJson"] = LegacyExportDetail::SanitizePeerLinkValue(*parsed, includeSecrets);
            }
        }
        if (snap.trustedPeerSlotsRaw.has_value())
        {
            Array slotsArr;
            for (auto const& s : LegacyExportDetail::ParseTrustedPeerSlotsUtf8(*snap.trustedPeerSlotsRaw))
            {
                Object so;
                so["host_id"] = Value(s.hostId);
                so["host_name"] = Value(s.hostName);
                so["os"] = Value(s.os);
                so["last_ip"] = Value(s.lastIp);
                slotsArr.push_back(Value(std::move(so)));
            }
            reg["TrustedPeerSlots"] = Value(std::move(slotsArr));
        }
        if (snap.localSeamWarpEnabled.has_value())
            reg["LocalSeamWarpEnabled"] = Value(*snap.localSeamWarpEnabled);

        if (snap.hotkeysJson.has_value())
        {
            if (auto parsed = PeerProtocol::Json::Parse(*snap.hotkeysJson))
            {
                reg["HotkeysJson"] = std::move(*parsed);
            }
        }
        if (snap.captureVolumeKeys.has_value())
            reg["CaptureVolumeKeys"] = Value(*snap.captureVolumeKeys);
        if (snap.gpuiBrightnessKeysEnabled.has_value())
            reg["GpuiBrightnessKeysEnabled"] = Value(*snap.gpuiBrightnessKeysEnabled);
        if (snap.softKvmJson.has_value())
        {
            if (auto parsed = PeerProtocol::Json::Parse(*snap.softKvmJson))
            {
                reg["SoftKvmJson"] = std::move(*parsed);
            }
        }
        if (!snap.crossMouseSpeedRaw.empty())
        {
            Object cmsObj;
            for (auto const& [regKey, rawVal] : snap.crossMouseSpeedRaw)
            {
                if (auto entry = LegacyExportDetail::ParseCrossMouseSpeedKeyAndValue(regKey, rawVal))
                {
                    cmsObj[entry->localHostId + "." + entry->peerHostId] = Value(entry->scale);
                }
            }
            if (!cmsObj.empty())
            {
                reg["CrossMouseSpeed"] = Value(std::move(cmsObj));
            }
        }
        if (snap.kvmEngineV3Enabled.has_value())
            reg["KvmEngineV3Enabled"] = Value(*snap.kvmEngineV3Enabled);

        if (snap.clipboardSyncEnabled.has_value())
            reg["ClipboardSyncEnabled"] = Value(*snap.clipboardSyncEnabled);
        if (snap.defaultPasteDirectory.has_value())
            reg["DefaultPasteDirectory"] = Value(*snap.defaultPasteDirectory);

        if (snap.audioVolumeRoutingMode.has_value())
        {
            reg["AudioVolumeRoutingMode"] = Value(
                *snap.audioVolumeRoutingMode == 1u ? "always_cursor_monitor" : "follow_active_output");
        }
        if (snap.autoSpeakerAec.has_value())
            reg["AutoSpeakerAec"] = Value(*snap.autoSpeakerAec);
        if (snap.audioRouterViewMode.has_value())
            reg["AudioRouterViewMode"] = Value(LegacyExportDetail::RouterViewModeToName(*snap.audioRouterViewMode));
        if (snap.audioRouterExpanded.has_value())
            reg["AudioRouterExpanded"] = Value(*snap.audioRouterExpanded);
        if (snap.audioMicExpanded.has_value())
            reg["AudioMicExpanded"] = Value(*snap.audioMicExpanded);
        if (snap.audioExpandedColumn.has_value())
            reg["AudioExpandedColumn"] = Value(LegacyExportDetail::ExpandedColumnToName(*snap.audioExpandedColumn));
        if (snap.audioFocusedOutputId.has_value())
            reg["AudioFocusedOutputId"] = Value(*snap.audioFocusedOutputId);
        if (snap.audioEndpointAcousticOffsetsRaw.has_value())
        {
            auto offsetMap = LegacyExportDetail::ParseTabNumberMapUtf8(
                *snap.audioEndpointAcousticOffsetsRaw,
                -kMaxAudioEndpointAcousticOffsetMs,
                kMaxAudioEndpointAcousticOffsetMs);
            Object offObj;
            for (auto const& [k, v] : offsetMap) offObj[k] = Value(v);
            reg["AudioEndpointAcousticOffsets"] = Value(std::move(offObj));
        }

        if (snap.gpuiPreferencesRaw.has_value())
        {
            Object gpObj;
            gpObj["raw"] = Value(static_cast<int64_t>(*snap.gpuiPreferencesRaw));
            if (auto bits = DecodeGpuiPreferences(*snap.gpuiPreferencesRaw))
            {
                gpObj["theme"] = Value(bits->soft ? "soft" : "glass");
                gpObj["appearance"] = Value(bits->dark ? "dark" : "light");
                gpObj["emboss_depth"] = Value(static_cast<int64_t>(bits->embossDepth));
                gpObj["show_picture_controls"] = Value(bits->showPictureControls);
                gpObj["show_audio_mixer"] = Value(bits->showAudioMixer);
                gpObj["show_display_power"] = Value(bits->showDisplayPower);
                gpObj["show_topology_rebuild"] = Value(bits->showTopologyRebuild);
                gpObj["reduced_motion"] = Value(bits->reducedMotion);
            }
            reg["GpuiPreferences"] = Value(std::move(gpObj));
        }
        if (snap.gpuiHudEnabled.has_value())
            reg["GpuiHudEnabled"] = Value(*snap.gpuiHudEnabled);
        if (snap.gpuiFilesNoticeEnabled.has_value())
            reg["GpuiFilesNoticeEnabled"] = Value(*snap.gpuiFilesNoticeEnabled);
        if (snap.gpuiDevicesNoticeEnabled.has_value())
            reg["GpuiDevicesNoticeEnabled"] = Value(*snap.gpuiDevicesNoticeEnabled);
        if (snap.showMonitorVolumeOsd.has_value())
            reg["ShowMonitorVolumeOsd"] = Value(*snap.showMonitorVolumeOsd);
        if (snap.showPictureControlsInPanel.has_value())
            reg["ShowPictureControlsInPanel"] = Value(*snap.showPictureControlsInPanel);
        if (snap.showDisplayCardInPanel.has_value())
            reg["ShowDisplayCardInPanel"] = Value(*snap.showDisplayCardInPanel);
        if (snap.showAudioMixerInPanel.has_value())
            reg["ShowAudioMixerInPanel"] = Value(*snap.showAudioMixerInPanel);

        if (snap.debugLogging.has_value())
            reg["DebugLogging"] = Value(*snap.debugLogging);
        if (snap.launchAtLogin.has_value())
            reg["LaunchAtLogin"] = Value(*snap.launchAtLogin);

        if (snap.firstRunSystemAuthPrompted.has_value())
            reg["FirstRunSystemAuthPrompted"] = Value(*snap.firstRunSystemAuthPrompted);

        // Recovery WALs (Spec §2.5 -> state.json recovery_wal)
        Object recoveryWal;
        if (snap.audioMuteRecoveryRaw.has_value())
        {
            reg["AudioMuteRecovery"] = Value(*snap.audioMuteRecoveryRaw);
            recoveryWal["audio_mute_recovery"] = Value(*snap.audioMuteRecoveryRaw);
        }
        if (snap.audioSessionMuteRecoveryRaw.has_value())
        {
            reg["AudioSessionMuteRecovery"] = Value(*snap.audioSessionMuteRecoveryRaw);
            recoveryWal["audio_session_mute_recovery"] = Value(*snap.audioSessionMuteRecoveryRaw);
        }
        if (snap.audioDefaultRenderRecoveryUid.has_value())
        {
            reg["AudioDefaultRenderRecoveryUid"] = Value(*snap.audioDefaultRenderRecoveryUid);
            recoveryWal["audio_default_render_recovery_uid"] = Value(*snap.audioDefaultRenderRecoveryUid);
        }

        root["registry"] = Value(std::move(reg));
        if (!recoveryWal.empty())
        {
            root["recovery_wal"] = Value(std::move(recoveryWal));
        }
        if (includeSecrets && !bleTokens.empty())
        {
            secrets["ble_tokens"] = Value(std::move(bleTokens));
        }
        if (includeSecrets && !secrets.empty())
        {
            root["secrets"] = Value(std::move(secrets));
        }
        return Value(std::move(root));
    }

    inline std::string ExportLegacyRegistryJson(
        LegacyRegistrySnapshot const& snap,
        bool includeSecrets = true)
    {
        return PeerProtocol::Json::Stringify(BuildLegacyRegistryExportValue(snap, includeSecrets));
    }

#ifdef _WIN32
    // Strictly READ-ONLY Win32 HKCU Registry reader (never opens with write permissions,
    // never creates or deletes keys, preserves Registry 100% intact for downgrade rollback).
    class Win32ReadOnlyLegacyRegistrySource final : public ILegacyRegistrySource
    {
    public:
        explicit Win32ReadOnlyLegacyRegistrySource(
            std::wstring primarySubKey = L"Software\\Wuhan\\MiDisplay",
            std::wstring fallbackSubKey = L"Software\\Wuhan\\MonitorSwitch")
            : m_primarySubKey(std::move(primarySubKey))
            , m_fallbackSubKey(std::move(fallbackSubKey))
        {
        }

        std::optional<std::string> ReadStringUtf8(std::string_view keyName) const override
        {
            std::wstring const nameW = DetailP1::Utf8ToWideInline(std::string(keyName));
            if (auto v = ReadStringFrom(m_primarySubKey.c_str(), nameW.c_str()))
            {
                return DetailP1::WideToUtf8Inline(*v);
            }
            if (!m_fallbackSubKey.empty() && !PrimaryHasAnyKey())
            {
                if (auto v = ReadStringFrom(m_fallbackSubKey.c_str(), nameW.c_str()))
                {
                    return DetailP1::WideToUtf8Inline(*v);
                }
            }
            return std::nullopt;
        }

        std::optional<uint32_t> ReadDword(std::string_view keyName) const override
        {
            std::wstring const nameW = DetailP1::Utf8ToWideInline(std::string(keyName));
            if (auto v = ReadDwordFrom(m_primarySubKey.c_str(), nameW.c_str()))
            {
                return v;
            }
            if (!m_fallbackSubKey.empty() && !PrimaryHasAnyKey())
            {
                if (auto v = ReadDwordFrom(m_fallbackSubKey.c_str(), nameW.c_str()))
                {
                    return v;
                }
            }
            return std::nullopt;
        }

        std::map<std::string, std::string> ReadStringsWithPrefixUtf8(std::string_view prefix) const override
        {
            std::map<std::string, std::string> out;
            HKEY key = nullptr;
            if (::RegOpenKeyExW(HKEY_CURRENT_USER, m_primarySubKey.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS)
            {
                return out;
            }
            std::wstring const prefixW = DetailP1::Utf8ToWideInline(std::string(prefix));
            DWORD index = 0;
            wchar_t nameBuf[512]{};
            for (;;)
            {
                DWORD nameLen = static_cast<DWORD>(std::size(nameBuf));
                DWORD type = 0;
                DWORD dataBytes = 0;
                LSTATUS const st = ::RegEnumValueW(key, index++, nameBuf, &nameLen, nullptr, &type, nullptr, &dataBytes);
                if (st == ERROR_NO_MORE_ITEMS) break;
                if (st != ERROR_SUCCESS || type != REG_SZ || dataBytes < sizeof(wchar_t)) continue;
                std::wstring nameW(nameBuf, nameLen);
                if (nameW.size() < prefixW.size() || nameW.compare(0, prefixW.size(), prefixW) != 0) continue;
                std::wstring valBuf(dataBytes / sizeof(wchar_t), L'\0');
                DWORD readBytes = dataBytes;
                if (::RegQueryValueExW(key, nameW.c_str(), nullptr, &type,
                        reinterpret_cast<LPBYTE>(valBuf.data()), &readBytes) == ERROR_SUCCESS
                    && type == REG_SZ)
                {
                    valBuf.resize(readBytes / sizeof(wchar_t));
                    while (!valBuf.empty() && valBuf.back() == L'\0') valBuf.pop_back();
                    if (!valBuf.empty())
                    {
                        out.emplace(DetailP1::WideToUtf8Inline(nameW), DetailP1::WideToUtf8Inline(valBuf));
                    }
                }
            }
            ::RegCloseKey(key);
            return out;
        }

        std::optional<bool> ReadLaunchAtLogin() const override
        {
            wchar_t cmd[MAX_PATH + 1]{};
            DWORD size = sizeof(cmd);
            LSTATUS const st = ::RegGetValueW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                L"MiDisplay",
                RRF_RT_REG_SZ,
                nullptr,
                cmd,
                &size);
            if (st == ERROR_FILE_NOT_FOUND || st == ERROR_PATH_NOT_FOUND) return false;
            if (st != ERROR_SUCCESS) return std::nullopt;
            return cmd[0] != L'\0';
        }

    private:
        bool PrimaryHasAnyKey() const
        {
            HKEY key = nullptr;
            if (::RegOpenKeyExW(HKEY_CURRENT_USER, m_primarySubKey.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS)
            {
                return false;
            }
            DWORD valueCount = 0;
            ::RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                &valueCount, nullptr, nullptr, nullptr, nullptr);
            ::RegCloseKey(key);
            return valueCount > 0u;
        }

        static std::optional<std::wstring> ReadStringFrom(wchar_t const* subKey, wchar_t const* valueName)
        {
            DWORD size = 0;
            DWORD type = 0;
            if (::RegGetValueW(HKEY_CURRENT_USER, subKey, valueName, RRF_RT_REG_SZ, &type, nullptr, &size) != ERROR_SUCCESS
                || size < sizeof(wchar_t))
            {
                return std::nullopt;
            }
            std::wstring buf(size / sizeof(wchar_t), L'\0');
            if (::RegGetValueW(HKEY_CURRENT_USER, subKey, valueName, RRF_RT_REG_SZ, &type, buf.data(), &size) != ERROR_SUCCESS)
            {
                return std::nullopt;
            }
            buf.resize(size / sizeof(wchar_t));
            while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
            return buf.empty() ? std::nullopt : std::optional<std::wstring>(std::move(buf));
        }

        static std::optional<uint32_t> ReadDwordFrom(wchar_t const* subKey, wchar_t const* valueName)
        {
            DWORD val = 0;
            DWORD size = sizeof(val);
            if (::RegGetValueW(HKEY_CURRENT_USER, subKey, valueName, RRF_RT_REG_DWORD, nullptr, &val, &size) != ERROR_SUCCESS)
            {
                return std::nullopt;
            }
            return static_cast<uint32_t>(val);
        }

        std::wstring m_primarySubKey;
        std::wstring m_fallbackSubKey;
    };
#endif
} // namespace Config
