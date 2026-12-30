#pragma once

#include "../../windows/TrayProtocol.h"
#include "bridge_types.hpp"
#include "ipc_protocol.hpp"
#include <algorithm>
#include <cstdint>
#include <cwchar>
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

struct BoundDisplay
{
    uint32_t key{ 0u };
    DisplayDto dto;
};

// Keep the recovery path available even when Windows has removed the last
// monitor from the desktop. Do not publish ADB addresses or pairing data.
template<typename Snapshot>
inline void WriteHardwareInputs(JsonWriter& w, const Snapshot& hw)
{
    w.BeginObject();
    w.KeyBool("busy", hw.busy);
    w.KeyUint("cancelId", hw.cancelId);
    w.KeyString("status", hw.status);
    w.Key("panels");
    w.BeginArray();
    for (const auto& panel : hw.panels)
    {
        w.BeginObject();
        w.KeyUint("id", panel.key);
        w.KeyString("name", panel.name);
        w.KeyBool("online", panel.online);
        w.KeyUint("input", panel.source);
        w.Key("ports");
        w.BeginArray();
        for (auto source : panel.inputs) w.Uint(source);
        w.EndArray();
        w.EndObject();
    }
    w.EndArray();
    w.EndObject();
}

namespace detail
{

inline bool WidePrefixEquals(const wchar_t* a, const wchar_t* b, size_t maxLen) noexcept
{
    if (!a || !b) return false;
    for (size_t i = 0; i < maxLen; ++i)
    {
        if (a[i] != b[i]) return false;
        if (a[i] == L'\0') return true;
    }
    return true;
}

inline bool IsPhysicalDisplay(const DisplayDto& d) noexcept
{
    return d.detail.kind != "virtual" && d.detail.kind != "offline";
}

inline constexpr size_t kMaxDisplayModesPerDisplay = 24u;
inline constexpr size_t kMaxDisplayModeRatesPerMode = 16u;

// Normalizes an arbitrary rotation to 0 / 90 / 180 / 270.
inline uint32_t NormalizeDisplayRotation(uint16_t raw) noexcept
{
    return static_cast<uint32_t>(((static_cast<uint32_t>(raw) % 360u) + 45u) / 90u % 4u) * 90u;
}

// The mode the display currently runs: the entry marked active, otherwise the entry matching width x height.
inline const DisplayModeOptionDto* FindCurrentMode(const DisplayDto& d) noexcept
{
    for (const auto& m : d.modes)
    {
        if (m.active) return &m;
    }
    for (const auto& m : d.modes)
    {
        if ((m.pxW == d.width && m.pxH == d.height) || (m.w == d.width && m.h == d.height)) return &m;
    }
    return nullptr;
}

inline DisplayTargetRef MakeTargetRef(const BoundDisplay& b)
{
    DisplayTargetRef ref{};
    ref.key = b.key;
    ref.slotIndex = b.dto.slotIndex;
    ref.stableId = b.dto.stableId;
    ref.monitorId = b.dto.monitorId;
    ref.kind = b.dto.detail.kind;
    ref.builtin = b.dto.builtin;
    ref.online = b.dto.online;
    ref.off = b.dto.off;
    ref.smart = b.dto.detail.smart;
    ref.ddc = b.dto.detail.ddc;
    return ref;
}

inline bool IsValidGpuiResultToken(std::string_view token) noexcept
{
    return token == "ok" ||
           token == "copied" ||
           token == "software" ||
           token == "restore" ||
           token == "refresh" ||
           token == "blind" ||
           token == "protected" ||
           token == "mismatch" ||
           token == "layoutDenied" ||
           token == "switchUnavailable" ||
           token == "identifyPeerUnavailable" ||
           token == "stale" ||
           token == "unconfirmed" ||
           token == "denied";
}

inline std::string NormalizeGpuiResult(std::string_view raw)
{
    if (IsValidGpuiResultToken(raw))
    {
        return std::string(raw);
    }
    return "denied";
}

inline std::string FormatTenths(double value)
{
    if (!(value >= 5.0 && value <= 200.0))
    {
        return {};
    }
    const long long tenths = static_cast<long long>(value * 10.0 + 0.5);
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10);
}

inline void WriteToolChoices(
    JsonWriter& w,
    std::string_view key,
    const std::vector<ToolChoiceDto>& choices,
    size_t maxItems = 64u)
{
    w.Key(key);
    w.BeginArray();
    const size_t limit = (std::min)(choices.size(), maxItems);
    for (size_t i = 0; i < limit; ++i)
    {
        const auto& c = choices[i];
        if (c.id == 0u) continue;
        w.BeginObject();
        w.KeyUint("id", c.id);
        w.KeyString("label", c.label);
        w.EndObject();
    }
    w.EndArray();
}

inline void WriteDisplayTools(JsonWriter& w, const DisplayToolsDto& t)
{
    w.BeginObject();
    w.KeyString("address", t.address);
    w.KeyString("device_id", t.deviceId);
    w.KeyString("feedback", t.feedback);
    w.KeyString("backend", t.backend);
    w.KeyString("capabilities", t.capabilities);
    w.KeyString("inches", t.inches);
    w.KeyBool("ble", t.ble);
    w.KeyBool("paired", t.paired);
    w.KeyBool("adb", t.adb);
    w.KeyBool("scanning", t.scanning);
    w.KeyBool("searching", t.searching);
    w.KeyBool("busy", t.busy);
    w.KeyBool("available", t.available);
    w.KeyBool("repair", t.repair);
    w.KeyBool("gamma", t.gamma);
    w.KeyBool("alpha", t.alpha);
    w.KeyBool("peer", t.peer);
    WriteToolChoices(w, "addresses", t.addresses, 64u);
    WriteToolChoices(w, "devices", t.devices, 64u);
    WriteToolChoices(w, "ports", t.ports, 64u);
    WriteToolChoices(w, "candidates", t.candidates, 64u);
    w.EndObject();
}

inline void WriteDisplayDetail(JsonWriter& w, const DisplayDetailDto& d)
{
    w.BeginObject();
    w.KeyString("kind", d.kind);
    w.KeyBool("main", d.main);
    w.KeyBool("smart", d.smart);
    w.KeyBool("ddc", d.ddc);
    w.KeyBool("connected", d.connected);
    w.KeyString("status", d.status);
    w.KeyInt("picture", d.picture);
    w.KeyBool("hdr", d.hdr);
    w.KeyInt("dimming", d.dimming);
    w.KeyInt("contrast", d.contrast);
    w.KeyBool("probing", d.probing);
    w.KeyBool("sync", d.sync);
    w.KeyBool("multi", d.multi);
    w.KeyBool("swap", d.swap);
    w.KeyBool("rebuild", d.rebuild);
    w.KeyString("phase", d.phase);
    if (d.hasTools || d.smart || d.ddc)
    {
        w.Key("tools");
        WriteDisplayTools(w, d.tools);
    }
    w.EndObject();
}

inline void WriteBoundDisplay(JsonWriter& w, const BoundDisplay& b)
{
    const auto& d = b.dto;
    w.BeginObject();
    w.KeyUint("key", b.key);
    w.KeyString("name", d.name);
    w.KeyBool("builtin", d.builtin);
    w.KeyUint("width", d.width);
    w.KeyUint("height", d.height);
    w.KeyUint("hz", d.hz);
    w.KeyUint("mmW", d.mmW);
    w.KeyUint("mmH", d.mmH);
    w.KeyString("channel", d.channel);
    w.KeyInt("light", std::clamp(d.light, -1, 100));
    w.KeyBool("off", d.off);
    w.KeyBool("canOff", d.canOff);
    w.Key("ports");
    w.BeginArray();
    const size_t portLimit = (std::min)(d.ports.size(), size_t(32u));
    for (size_t i = 0; i < portLimit; ++i)
    {
        const auto& p = d.ports[i];
        if (p.code == 0u) continue;
        w.BeginObject();
        w.KeyUint("code", p.code);
        w.KeyString("label", p.label);
        w.KeyInt("host", std::clamp(p.host, -1, 1));
        w.EndObject();
    }
    w.EndArray();
    w.KeyUint("input", d.input);
    w.KeyBool("writable", d.writable);
    w.KeyUint("rotation", NormalizeDisplayRotation(d.rotation));
    w.KeyBool("canRotate", d.canRotate);
    if (!d.modes.empty())
    {
        w.Key("modes");
        w.BeginArray();
        const size_t modeLimit = (std::min)(d.modes.size(), kMaxDisplayModesPerDisplay);
        for (size_t i = 0; i < modeLimit; ++i)
        {
            const auto& m = d.modes[i];
            w.BeginObject();
            w.KeyUint("id", m.id);
            w.KeyUint("w", m.w);
            w.KeyUint("h", m.h);
            w.KeyUint("pxW", m.pxW);
            w.KeyUint("pxH", m.pxH);
            w.KeyBool("hidpi", m.hidpi);
            w.Key("rates");
            w.BeginArray();
            const size_t rateLimit = (std::min)(m.rates.size(), kMaxDisplayModeRatesPerMode);
            for (size_t r = 0; r < rateLimit; ++r)
            {
                w.Uint(static_cast<uint64_t>(m.rates[r]));
            }
            w.EndArray();
            w.KeyBool("active", m.active);
            w.EndObject();
        }
        w.EndArray();
    }
    w.Key("detail");
    WriteDisplayDetail(w, d.detail);
    w.EndObject();
}

} // namespace detail

// Converts a TrayProtocol::Snapshot POD into pure C++20 SnapshotBuildInput (zero Win32 API dependency).
inline std::optional<SnapshotBuildInput> BuildFromTraySnapshot(
    const TrayProtocol::Snapshot& s,
    uint64_t session)
{
    using namespace TrayProtocol;
    if (session == 0u ||
        s.monitorCount < 0 || s.monitorCount > MaxMonitors ||
        s.physicalDisplayCount < 0 || s.physicalDisplayCount > MaxMonitors ||
        s.ddcInputCount < 0 || s.ddcInputCount > MaxDdcInputs)
    {
        return std::nullopt;
    }

    SnapshotBuildInput out{};
    out.session = session;
    out.selectedSlot = s.selectedMonitor;
    out.physicalDisplayCount = s.physicalDisplayCount;

    int activePhysicalCount = 0;
    for (int j = 0; j < s.physicalDisplayCount; ++j)
    {
        if (!s.physicalDisplays[j].isSoftDisconnected)
        {
            ++activePhysicalCount;
        }
    }
    const bool peerOnline = s.peerControlConnected || (s.peerStatus == PeerLinkStatus::Connected);

    const int totalCount = s.monitorCount + (s.hasBuiltinDisplay ? 1 : 0);
    out.displays.reserve(static_cast<size_t>(totalCount + s.physicalDisplayCount));

    std::vector<const wchar_t*> seenStableKeys;
    seenStableKeys.reserve(static_cast<size_t>(s.monitorCount + s.physicalDisplayCount));
    for (int i = 0; i < s.monitorCount; ++i)
    {
        if (s.monitors[i].stableKey[0] != L'\0')
        {
            seenStableKeys.push_back(s.monitors[i].stableKey);
        }
    }

    for (int i = 0; i < totalCount; ++i)
    {
        const bool builtin = (i == s.monitorCount);
        DisplayDto dto{};
        dto.builtin = builtin;
        dto.slotIndex = builtin ? -1 : i;

        if (builtin)
        {
            dto.stableId = "builtin";
            dto.name = WideToUtf8(s.builtinDisplayName);
            if (dto.name.empty())
            {
                dto.name = "内置显示器";
            }
            dto.channel = "内置亮度";
            dto.light = s.builtinBrightnessSupported ? std::clamp(s.builtinBrightness, 0, 100) : -1;
            dto.off = false;
            dto.canOff = false;
            dto.input = 0u;
            dto.writable = false;
            dto.online = true;
            dto.isSmart = false;
            dto.supportsDdcInput = false;

            for (int j = 0; j < s.physicalDisplayCount; ++j)
            {
                const auto& pd = s.physicalDisplays[j];
                if (pd.isBuiltin)
                {
                    dto.width = static_cast<uint32_t>((std::max)(0L, pd.bounds.right - pd.bounds.left));
                    dto.height = static_cast<uint32_t>((std::max)(0L, pd.bounds.bottom - pd.bounds.top));
                    dto.hz = pd.refreshRateHz > 0 ? static_cast<uint32_t>(pd.refreshRateHz) : dto.hz;
                    dto.mmW = static_cast<uint32_t>((std::max)(0, static_cast<int>(pd.orientedWidthMm)));
                    dto.mmH = static_cast<uint32_t>((std::max)(0, static_cast<int>(pd.orientedHeightMm)));
                    dto.detail.main = pd.isPrimary;
                    break;
                }
            }
            dto.detail.kind = "display";
            dto.detail.connected = true;
            out.displays.push_back(std::move(dto));
            continue;
        }

        const auto& tab = s.monitors[i];
        const bool selected = (i == s.selectedMonitor);
        const bool disconnected = tab.isManualSoftDisconnected || tab.isAutoSoftDisconnected;
        const bool smart = (tab.backend == DisplayBackend::Smart);
        const bool ddc = (tab.backend == DisplayBackend::Ddc);
        const std::string tabId = BoundedAsciiString(tab.id);
        const std::string tabStableKey = WideToUtf8(tab.stableKey);

        dto.monitorId = tabId;
        dto.stableId = tabId + ":" + tabStableKey;
        if (dto.stableId == ":")
        {
            dto.stableId = "slot:" + std::to_string(i);
        }
        dto.name = WideToUtf8(tab.name);
        if (dto.name.empty())
        {
            dto.name = "显示器 " + std::to_string(i + 1);
        }
        dto.online = tab.online;
        dto.isSmart = smart;
        dto.supportsDdcInput = tab.supportsDdcInput;
        dto.off = disconnected || (selected && s.selectedSoftDisconnected);
        dto.canOff = dto.off || peerOnline || (s.physicalDisplayCount > 0
            ? (activePhysicalCount >= 2)
            : (selected ? s.selectedCanSoftDisconnect : false));
        dto.writable = tab.online;

        if (smart)
        {
            dto.channel = "智能背光";
        }
        else if (ddc)
        {
            dto.channel = "DDC/CI";
        }
        else if (tab.forceAlphaOverlay || tab.controlTier == DisplayControlTier::Tier4AlphaOverlay)
        {
            dto.channel = "软件亮度 · 遮罩";
        }
        else
        {
            dto.channel = "软件亮度 · Gamma";
        }

#ifdef MIDISPLAY_GPUI_G3
        const int rawLight = tab.liveLight;
        const int rawInput = tab.liveInput;
#else
        const int rawLight = selected ? s.backlight : -1;
        const int rawInput = selected ? s.source : -1;
#endif
        dto.light = (tab.online && (smart || !dto.off)) ? std::clamp(rawLight, -1, 100) : -1;
        dto.input = smart ? static_cast<uint32_t>((std::max)(0, rawInput)) : 0u;

        bool matchedPhysicalIsSmart = false;
        for (int j = 0; j < s.physicalDisplayCount; ++j)
        {
            const auto& pd = s.physicalDisplays[j];
            if (tab.stableKey[0] != L'\0' && detail::WidePrefixEquals(tab.stableKey, pd.stableKey, 96u))
            {
                matchedPhysicalIsSmart = pd.isSmartMonitor;
                dto.width = static_cast<uint32_t>((std::max)(0L, pd.bounds.right - pd.bounds.left));
                dto.height = static_cast<uint32_t>((std::max)(0L, pd.bounds.bottom - pd.bounds.top));
                if (pd.refreshRateHz > 0 && dto.hz == 0u)
                {
                    dto.hz = static_cast<uint32_t>(pd.refreshRateHz);
                }
                dto.mmW = static_cast<uint32_t>((std::max)(0, static_cast<int>(pd.orientedWidthMm)));
                dto.mmH = static_cast<uint32_t>((std::max)(0, static_cast<int>(pd.orientedHeightMm)));
                dto.detail.main = pd.isPrimary;
                dto.detail.hdr = pd.isHdrActive;
                if (pd.ddcContrastSupported)
                {
                    dto.detail.contrast = std::clamp(pd.ddcContrast, 0, 100);
                }
                if ((ddc || (!smart && matchedPhysicalIsSmart))
                    && pd.manualDiagonalInches >= 5.0 && pd.manualDiagonalInches <= 200.0)
                {
                    dto.detail.tools.inches = detail::FormatTenths(pd.manualDiagonalInches);
                }
                break;
            }
        }

        const bool isUnpairedSmartFallback = (!smart && matchedPhysicalIsSmart);

        if (smart)
        {
            constexpr uint32_t kCodes[4] = { 29u, 23u, 24u, 30u };
            constexpr const char* kNames[4] = { "DP", "HDMI 1", "HDMI 2", "USB-C" };
            for (int j = 0; j < 4; ++j)
            {
                if ((tab.supportedInputsMask & (1u << j)) != 0u)
                {
                    int const os = selected ? s.portHostOs[j] : 0;
                    int const host = (os == 1) ? 1 : (os == 2) ? 0 : -1;
                    dto.ports.push_back(PortDto{ kCodes[j], kNames[j], host });
                }
            }
        }
        else if (!isUnpairedSmartFallback && selected && tab.supportsDdcInput)
        {
            uint32_t matchedExact = 0u;
            uint32_t matchedCode = 0u;
            uint32_t localAnchored = 0u;
            for (int j = 0; j < s.ddcInputCount; ++j)
            {
                const auto& di = s.ddcInputs[j];
                uint32_t const encoded = (static_cast<uint32_t>(di.vcpOpcode) << 16) | static_cast<uint32_t>(di.code);
                if (encoded == 0u) continue;
                int const host = di.isLocalAnchored ? 0 : (di.isPeerAnchored ? 1 : -1);
                std::string label = WideToUtf8(di.label);
                dto.ports.push_back(PortDto{ encoded, label, host });
                dto.detail.tools.ports.push_back(ToolChoiceDto{
                    encoded,
                    di.isLocalAnchored ? (label + " · 本机") : label
                });
                if (rawInput > 0)
                {
                    uint32_t const rawU = static_cast<uint32_t>(rawInput);
                    if (matchedExact == 0u && rawU == encoded)
                    {
                        matchedExact = encoded;
                    }
                    else if (matchedCode == 0u && rawU == static_cast<uint32_t>(di.code))
                    {
                        matchedCode = encoded;
                    }
                }
                if (localAnchored == 0u && di.isLocalAnchored)
                {
                    localAnchored = encoded;
                }
            }
            dto.input = (matchedExact != 0u) ? matchedExact
                      : (matchedCode != 0u)  ? matchedCode
                                             : localAnchored;
        }

        dto.detail.kind = "display";
        dto.detail.smart = smart || isUnpairedSmartFallback;
        dto.detail.ddc = ddc && !isUnpairedSmartFallback;
        dto.detail.connected = isUnpairedSmartFallback ? false : tab.online;
        dto.detail.sync = s.syncInputSwitch;
        dto.detail.multi = (s.monitorCount >= 2);
        dto.detail.swap = s.canSwapDisplayBindings;
        dto.detail.hasTools = smart || ddc || isUnpairedSmartFallback;
        if (smart)
        {
            dto.detail.tools.repair = selected && s.canRepairBleViaAdb;
            dto.detail.tools.busy = selected && s.bleRepairing;
            if (selected)
            {
                dto.detail.tools.feedback = WideToUtf8(s.bleRepairMessage);
            }
        }
        else if (ddc && !isUnpairedSmartFallback)
        {
            dto.detail.tools.alpha = tab.forceAlphaOverlay;
            dto.detail.tools.peer = selected && s.canRelayPullBackToLocal;
        }
        if (selected)
        {
            dto.detail.status = WideToUtf8(s.statusSummary);
            if (!isUnpairedSmartFallback)
            {
                dto.detail.picture = s.pictureMode;
                dto.detail.dimming = s.localDimming;
            }
            dto.detail.hdr = dto.detail.hdr || s.isHdr || s.selectedHdrActive;
            if (s.selectedSupportsContrast)
            {
                dto.detail.contrast = std::clamp(s.selectedContrast, 0, 100);
            }
        }

        out.displays.push_back(std::move(dto));
    }

    // Surface physical displays not yet bound to any s.monitors[] profile (e.g. unpaired smart monitors on fresh install).
    for (int j = 0; j < s.physicalDisplayCount; ++j)
    {
        const auto& pd = s.physicalDisplays[j];
        if (pd.stableKey[0] == L'\0' || pd.isBuiltin)
        {
            continue;
        }
        bool alreadySeen = false;
        for (const wchar_t* key : seenStableKeys)
        {
            if (detail::WidePrefixEquals(key, pd.stableKey, 96u))
            {
                alreadySeen = true;
                break;
            }
        }
        if (alreadySeen)
        {
            continue;
        }
        seenStableKeys.push_back(pd.stableKey);

        DisplayDto dto{};
        dto.slotIndex = -1;
        dto.builtin = false;
        dto.stableId = "phys:" + WideToUtf8(pd.stableKey);
        dto.name = WideToUtf8(pd.title);
        if (dto.name.empty())
        {
            dto.name = "外接显示器";
        }
        dto.width = static_cast<uint32_t>((std::max)(0L, pd.bounds.right - pd.bounds.left));
        dto.height = static_cast<uint32_t>((std::max)(0L, pd.bounds.bottom - pd.bounds.top));
        dto.hz = pd.refreshRateHz > 0 ? static_cast<uint32_t>(pd.refreshRateHz) : dto.hz;
        dto.mmW = static_cast<uint32_t>((std::max)(0, static_cast<int>(pd.orientedWidthMm)));
        dto.mmH = static_cast<uint32_t>((std::max)(0, static_cast<int>(pd.orientedHeightMm)));
        dto.light = -1;
        dto.input = 0u;
        dto.off = pd.isSoftDisconnected;
        dto.canOff = dto.off || peerOnline || (activePhysicalCount >= 2);
        dto.writable = false;
        dto.online = false;
        dto.isSmart = pd.isSmartMonitor;
        dto.supportsDdcInput = false;
        dto.channel = pd.isSmartMonitor ? "智能背光 · 未配对" : "外接显示器";

        dto.detail.kind = "display";
        dto.detail.main = pd.isPrimary;
        dto.detail.smart = pd.isSmartMonitor;
        dto.detail.ddc = !pd.isSmartMonitor;
        dto.detail.connected = false;
        dto.detail.hdr = pd.isHdrActive;
        dto.detail.sync = s.syncInputSwitch;
        dto.detail.multi = (s.monitorCount >= 2);
        dto.detail.swap = s.canSwapDisplayBindings;
        dto.detail.hasTools = true;
        dto.detail.status = pd.isSoftDisconnected
            ? "已软断开 · 点击可恢复连接"
            : (pd.isSmartMonitor ? "未配对 · 请连接蓝牙或无线 ADB" : "未就绪");
        if (pd.manualDiagonalInches >= 5.0 && pd.manualDiagonalInches <= 200.0)
        {
            dto.detail.tools.inches = detail::FormatTenths(pd.manualDiagonalInches);
        }
        if (!pd.isSmartMonitor)
        {
            dto.detail.tools.alpha = pd.forceAlphaOverlay;
        }

        out.displays.push_back(std::move(dto));
    }

    return out;
}

// Merges catalogue-only virtual displays and offline smart-monitor profiles into a snapshot input
// while enforcing the 16-display hard cap and setting overflow if entries were trimmed.
inline SnapshotBuildInput BuildDisplayCatalogInput(
    SnapshotBuildInput base,
    const std::vector<DisplayDto>& virtualDisplays,
    const std::vector<DisplayDto>& offlineProfiles)
{
    auto appendEntry = [&](DisplayDto dto, bool isOffline) {
        if (base.displays.size() >= kMaxGpuiDisplays)
        {
            base.overflow = true;
            return;
        }
        dto.builtin = false;
        dto.slotIndex = -1;
        dto.ports.clear();
        dto.input = 0u;
        dto.rotation = 0u;
        dto.canRotate = false;
        dto.modes.clear();
        dto.light = -1;
        dto.canOff = false;
        dto.writable = false;
        if (isOffline)
        {
            dto.width = 0u;
            dto.height = 0u;
            dto.hz = 0u;
            dto.mmW = 0u;
            dto.mmH = 0u;
            if (dto.channel.empty())
            {
                dto.channel = "未接视频线";
            }
            dto.off = true;
            dto.online = false;
            dto.isSmart = true;
            dto.supportsDdcInput = false;
            dto.detail.kind = "offline";
            dto.detail.smart = true;
            dto.detail.ddc = false;
            dto.detail.hasTools = true;
        }
        else
        {
            if (dto.channel.empty())
            {
                dto.channel = "虚拟显示器";
            }
            dto.off = false;
            dto.isSmart = false;
            dto.supportsDdcInput = false;
            dto.detail.kind = "virtual";
            dto.detail.smart = false;
            dto.detail.ddc = false;
            dto.detail.hasTools = false;
        }
        base.displays.push_back(std::move(dto));
    };

    for (const auto& v : virtualDisplays)
    {
        appendEntry(v, false);
    }
    for (const auto& o : offlineProfiles)
    {
        appendEntry(o, true);
    }
    if (base.displays.size() > kMaxGpuiDisplays)
    {
        base.displays.resize(kMaxGpuiDisplays);
        base.overflow = true;
    }
    return base;
}

// Serializes full GPUI JSON Snapshot with <= 128 KiB graceful degradation and overflow signaling.
class SnapshotSerializer
{
public:
    static std::optional<std::string> Serialize(
        uint64_t session,
        uint32_t generation,
        const std::vector<BoundDisplay>& displays,
        bool baseOverflow,
        uint64_t ack,
        std::string_view result,
        const SnapshotSections& sections = {})
    {
        constexpr uint64_t kMaxSessionId = (std::numeric_limits<uint32_t>::max)();
        if (session == 0u || session > kMaxSessionId || generation == 0u)
        {
            return std::nullopt;
        }

        const bool displayTruncated = displays.size() > kMaxGpuiDisplays;
        const size_t emitDisplays = (std::min)(displays.size(), kMaxGpuiDisplays);

        constexpr SnapshotTrimLevel kLevels[3] = {
            SnapshotTrimLevel::Full,
            SnapshotTrimLevel::TrimInactiveTransfers,
            SnapshotTrimLevel::TrimInactiveTransfersAndClipboard,
        };

        for (SnapshotTrimLevel level : kLevels)
        {
            const bool forceOverflow = baseOverflow || displayTruncated || (level != SnapshotTrimLevel::Full);
            std::string json = EncodePass(
                session,
                generation,
                displays,
                emitDisplays,
                forceOverflow,
                ack,
                result,
                sections,
                level);
            if (json.size() <= kMaxGpuiSnapshotJsonBytes)
            {
                return json;
            }
        }

        // Still over 128 KiB even after all trim levels: refuse to send truncated half-JSON.
        return std::nullopt;
    }

private:
    static std::string EncodePass(
        uint64_t session,
        uint32_t generation,
        const std::vector<BoundDisplay>& displays,
        size_t emitDisplays,
        bool overflowFlag,
        uint64_t ack,
        std::string_view result,
        const SnapshotSections& sections,
        SnapshotTrimLevel trimLevel)
    {
        JsonWriter w;
        w.Reserve(4096u);
        w.BeginObject();
        w.KeyUint("version", kProtocolVersion);
        w.KeyUint("session", session);
        w.KeyUint("generation", generation);
        w.Key("displays");
        w.BeginArray();
        for (size_t i = 0; i < emitDisplays; ++i)
        {
            detail::WriteBoundDisplay(w, displays[i]);
        }
        w.EndArray();

        bool trimmed = false;
        // Write optional sections first into a temporary writer only if we need to detect overflow?
        // Even simpler: for Full pass overflowFlag is baseOverflow||displayTruncated; for trim passes
        // overflowFlag is already true, so we can stream directly in one pass!
        w.KeyBool("overflow", overflowFlag);
        w.KeyUint("ack", ack);
        w.KeyString("result", result);

        if (sections.collaboration)
        {
            w.Key("collaboration");
            trimmed = sections.collaboration(w, trimLevel) || trimmed;
        }
        if (sections.audio)
        {
            w.Key("audio");
            trimmed = sections.audio(w, trimLevel) || trimmed;
        }
        if (sections.layout)
        {
            w.Key("layout");
            trimmed = sections.layout(w, trimLevel) || trimmed;
        }
        if (sections.preferences)
        {
            w.Key("preferences");
            trimmed = sections.preferences(w, trimLevel) || trimmed;
        }
        if (sections.hardware)
        {
            w.Key("hardware");
            sections.hardware(w);
        }

        (void)trimmed;
        w.EndObject();
        return w.Take();
    }
};

// Pure C++20 G3 display bridge state machine: generation tracking, stable keys, anti-replay, and ack/result.
class DisplayBridge
{
public:
    void UpdateState(const SnapshotBuildInput& input)
    {
        session_ = input.session;
        baseOverflow_ = input.overflow;

        std::vector<BoundDisplay> nextDisplays;
        nextDisplays.reserve(input.displays.size());
        std::vector<TopologyEntry> nextTopology;
        nextTopology.reserve(input.displays.size());
        std::unordered_set<uint32_t> seenKeys;

        for (size_t i = 0; i < input.displays.size(); ++i)
        {
            const auto& dto = input.displays[i];
            std::string stable = dto.stableId.empty()
                ? ("display-index:" + std::to_string(i))
                : dto.stableId;
            uint32_t key = idTable_.Intern(stable);
            if (key == 0u || !seenKeys.insert(key).second)
            {
                // Ensure unique non-zero key even if caller passed duplicate stableId.
                key = idTable_.Intern(stable + "#" + std::to_string(i));
                if (key == 0u || !seenKeys.insert(key).second)
                {
                    continue;
                }
            }
            nextDisplays.push_back(BoundDisplay{ key, dto });
            nextTopology.push_back(TopologyEntry{ key, dto.slotIndex, dto.builtin, dto.monitorId, dto.detail.kind });
        }

        if (generation_ == 0u || topology_ != nextTopology)
        {
            ++generation_;
            topology_ = std::move(nextTopology);
        }
        displays_ = std::move(nextDisplays);
    }

    std::optional<std::string> BuildSnapshotJson(const SnapshotSections& sections = {}) const
    {
        return SnapshotSerializer::Serialize(
            session_,
            generation_,
            displays_,
            baseOverflow_,
            pendingAck_,
            pendingResult_,
            sections);
    }

    CommandResult HandleCommandJson(
        std::string_view rawJson,
        IHostBackend& backend,
        uint64_t expectedSession)
    {
        auto parsed = ParseCommandJson(rawJson);
        if (!parsed)
        {
            return CommandResult{ "denied", 0u };
        }
        const CommandJson& cmd = *parsed;

        const uint64_t lastForKey = LastRequestIdForKey(cmd.key);
        const auto env = ValidateCommandEnvelope(cmd, expectedSession, generation_, lastForKey);
        if (env.status == EnvelopeStatus::Stale)
        {
            lastRequestByKey_[cmd.key] = cmd.request;
            maxRequestId_ = (std::max)(maxRequestId_, cmd.request);
            if (cmd.op == "refresh" && cmd.key == 0u)
            {
                CommandResult res{ backend.RefreshDisplays() ? "refresh" : "denied", cmd.request };
                pendingAck_ = cmd.request;
                pendingResult_ = res.status;
                return res;
            }
            pendingAck_ = cmd.request;
            pendingResult_ = "stale";
            return CommandResult{ "stale", cmd.request };
        }
        if (env.status == EnvelopeStatus::Denied)
        {
            // Untrusted session/version or replay attack: do not advance replay watermarks.
            constexpr uint64_t kMaxSessionId = (std::numeric_limits<uint32_t>::max)();
            if (cmd.version == kProtocolVersion && expectedSession != 0u &&
                expectedSession <= kMaxSessionId && cmd.session == expectedSession && cmd.request != 0u)
            {
                return CommandResult{ "denied", cmd.request };
            }
            return CommandResult{ "denied", 0u };
        }

        lastRequestByKey_[cmd.key] = cmd.request;
        maxRequestId_ = (std::max)(maxRequestId_, cmd.request);
        CommandResult res = DispatchValidCommand(cmd, backend);
        pendingAck_ = cmd.request;
        pendingResult_ = res.status;
        return res;
    }

    void ClearPendingAck()
    {
        pendingAck_ = 0u;
        pendingResult_.clear();
    }

    void ResetSessionReplayWindow() noexcept
    {
        lastRequestByKey_.clear();
        maxRequestId_ = 0u;
        pendingAck_ = 0u;
        pendingResult_.clear();
    }

    uint32_t Generation() const noexcept { return generation_; }
    uint64_t Session() const noexcept { return session_; }
    uint64_t LastRequestId() const noexcept { return maxRequestId_; }
    uint64_t LastRequestIdForKey(uint32_t key) const noexcept
    {
        auto it = lastRequestByKey_.find(key);
        return it == lastRequestByKey_.end() ? 0u : it->second;
    }
    uint64_t PendingAck() const noexcept { return pendingAck_; }
    const std::string& PendingResult() const noexcept { return pendingResult_; }
    const std::vector<BoundDisplay>& Displays() const noexcept { return displays_; }
    StableIdTable& IdTable() noexcept { return idTable_; }
    const StableIdTable& IdTable() const noexcept { return idTable_; }

    const BoundDisplay* FindByKey(uint32_t key) const noexcept
    {
        for (const auto& d : displays_)
        {
            if (d.key == key)
            {
                return &d;
            }
        }
        return nullptr;
    }

private:
    struct TopologyEntry
    {
        uint32_t key{ 0u };
        int slotIndex{ -1 };
        bool builtin{ false };
        std::string monitorId;
        std::string kind;

        bool operator==(const TopologyEntry& other) const noexcept = default;
    };

    static CommandResult DispatchDisplayManagement(
        const BoundDisplay* target,
        const CommandJson& cmd,
        IHostBackend& backend)
    {
        const uint64_t reqId = cmd.request;
        if (!target)
        {
            return { detail::NormalizeGpuiResult(backend.DispatchDisplayManagementCommand(nullptr, cmd)), reqId };
        }
        const DisplayTargetRef ref = detail::MakeTargetRef(*target);
        return { detail::NormalizeGpuiResult(backend.DispatchDisplayManagementCommand(&ref, cmd)), reqId };
    }

    CommandResult DispatchValidCommand(const CommandJson& cmd, IHostBackend& backend)
    {
        const uint64_t reqId = cmd.request;
        if (cmd.op == "hw.input" || cmd.op == "hw.cancel")
        {
            if (!cmd.key || !cmd.text.empty() || !cmd.text2.empty()) return { "denied", reqId };
            // Session and replay checks ran above. The controller revalidates
            // the profile/transaction and input against its live catalogue.
            bool const accepted = cmd.op == "hw.cancel"
                ? (cmd.value == 0 && backend.CancelHardwareInput(cmd.key))
                : ((cmd.value == 23 || cmd.value == 24 || cmd.value == 29 || cmd.value == 30)
                    && backend.SwitchHardwareInput(cmd.key, cmd.value));
            return { accepted ? "ok" : "denied", reqId };
        }
        if (cmd.op == "refresh")
        {
            if (cmd.key != 0u) return { "denied", reqId };
            return { backend.RefreshDisplays() ? "refresh" : "denied", reqId };
        }
        if (cmd.op == "all")
        {
            if (cmd.key != 0u) return { "denied", reqId };
            return { backend.WakeAllDisplays() ? "ok" : "denied", reqId };
        }
        if (cmd.op == "select")
        {
            const auto* target = FindByKey(cmd.key);
            if (!target) return { "denied", reqId };
            if (target->dto.builtin || target->dto.slotIndex < 0 || !detail::IsPhysicalDisplay(target->dto))
            {
                return { "ok", reqId };
            }
            return { backend.SelectDisplay(target->dto.slotIndex) ? "ok" : "denied", reqId };
        }
        if (cmd.op == "light")
        {
            if (cmd.value > 100u) return { "denied", reqId };
            const auto* target = FindByKey(cmd.key);
            if (!target) return { "denied", reqId };
            if (target->dto.builtin)
            {
                if (target->dto.light < 0) return { "denied", reqId };
                return { backend.SetBuiltinBrightness(static_cast<int>(cmd.value)) ? "ok" : "denied", reqId };
            }
            if (!target->dto.online || (!target->dto.isSmart && target->dto.off) || target->dto.slotIndex < 0)
            {
                return { "denied", reqId };
            }
            return { backend.SetBrightness(target->dto.slotIndex, static_cast<int>(cmd.value)) ? "ok" : "denied", reqId };
        }
        if (cmd.op == "input")
        {
            const auto* target = FindByKey(cmd.key);
            if (!target || target->dto.builtin || !target->dto.online || !target->dto.writable)
            {
                return { "denied", reqId };
            }
            bool portAllowed = false;
            for (const auto& p : target->dto.ports)
            {
                if (p.code == cmd.value)
                {
                    portAllowed = true;
                    break;
                }
            }
            if (!portAllowed)
            {
                return { "denied", reqId };
            }
            return {
                backend.SwitchInput(target->dto.slotIndex, target->dto.isSmart, cmd.value) ? "ok" : "denied",
                reqId
            };
        }
        if (cmd.op == "power")
        {
            if (cmd.value > 1u) return { "denied", reqId };
            const auto* target = FindByKey(cmd.key);
            if (!target || target->dto.builtin)
            {
                return { "denied", reqId };
            }
            const bool wantOn = (cmd.value == 1u);
            if (!wantOn)
            {
                if (!target->dto.canOff)
                {
                    return { "protected", reqId };
                }
                if (target->dto.off)
                {
                    return { "denied", reqId };
                }
            }
            else
            {
                if (!target->dto.off)
                {
                    return { "denied", reqId };
                }
            }
            if (target->dto.slotIndex < 0)
            {
                return DispatchDisplayManagement(target, cmd, backend);
            }
            return { backend.SetDisplayPower(target->dto.slotIndex, wantOn) ? "ok" : "denied", reqId };
        }

        // G4 global / target-optional display management ops
        if (cmd.op == "sync" ||
            cmd.op == "swap" ||
            cmd.op == "rebuild" ||
            cmd.op == "endDiscovery" ||
            cmd.op == "report" ||
            cmd.op == "scan" ||
            cmd.op == "permissions" ||
            cmd.op == "restart")
        {
            if (cmd.op == "sync")
            {
                if (cmd.value > 1u) return { "denied", reqId };
            }
            else if (cmd.value != 0u)
            {
                return { "denied", reqId };
            }
            const BoundDisplay* target = nullptr;
            if (cmd.key != 0u)
            {
                target = FindByKey(cmd.key);
                if (!target) return { "denied", reqId };
            }
            return DispatchDisplayManagement(target, cmd, backend);
        }

        // G4 display-targeted management ops
        if (cmd.op == "picture")
        {
            if (cmd.value > 2u) return { "denied", reqId };
            const auto* target = FindByKey(cmd.key);
            if (!target || !target->dto.detail.smart || !target->dto.detail.connected ||
                !detail::IsPhysicalDisplay(target->dto) || target->dto.off)
            {
                return { "denied", reqId };
            }
            return DispatchDisplayManagement(target, cmd, backend);
        }
        if (cmd.op == "dimming")
        {
            if (cmd.value > 3u) return { "denied", reqId };
            const auto* target = FindByKey(cmd.key);
            if (!target || !target->dto.detail.smart || !target->dto.detail.connected ||
                !detail::IsPhysicalDisplay(target->dto) || target->dto.off)
            {
                return { "denied", reqId };
            }
            return DispatchDisplayManagement(target, cmd, backend);
        }
        if (cmd.op == "contrast")
        {
            if (cmd.value > 100u) return { "denied", reqId };
            const auto* target = FindByKey(cmd.key);
            if (!target || !target->dto.detail.ddc ||
                !detail::IsPhysicalDisplay(target->dto) || target->dto.off)
            {
                return { "denied", reqId };
            }
            return DispatchDisplayManagement(target, cmd, backend);
        }
        if (cmd.op == "rotation")
        {
            if (!cmd.text.empty() || !cmd.text2.empty()) return { "denied", reqId };
            if (cmd.value != 0u && cmd.value != 90u && cmd.value != 180u && cmd.value != 270u)
            {
                return { "denied", reqId };
            }
            const auto* target = FindByKey(cmd.key);
            if (!target || target->dto.off || target->dto.builtin ||
                !target->dto.canRotate || !detail::IsPhysicalDisplay(target->dto) ||
                target->dto.width <= 1u || target->dto.height <= 1u)
            {
                return { "denied", reqId };
            }
            return DispatchDisplayManagement(target, cmd, backend);
        }
        if (cmd.op == "displayMode")
        {
            if (!cmd.text.empty() || !cmd.text2.empty() || cmd.value == 0u) return { "denied", reqId };
            const auto* target = FindByKey(cmd.key);
            if (!target || target->dto.off || !detail::IsPhysicalDisplay(target->dto) ||
                target->dto.width <= 1u || target->dto.height <= 1u)
            {
                return { "denied", reqId };
            }
            bool idMatched = false;
            for (const auto& m : target->dto.modes)
            {
                if (m.id == cmd.value)
                {
                    idMatched = true;
                    break;
                }
            }
            if (!idMatched) return { "denied", reqId };
            return DispatchDisplayManagement(target, cmd, backend);
        }
        if (cmd.op == "refreshRate")
        {
            if (!cmd.text.empty() || !cmd.text2.empty() || cmd.value == 0u) return { "denied", reqId };
            const auto* target = FindByKey(cmd.key);
            if (!target || target->dto.off || !detail::IsPhysicalDisplay(target->dto) ||
                target->dto.width <= 1u || target->dto.height <= 1u)
            {
                return { "denied", reqId };
            }
            const auto* current = detail::FindCurrentMode(target->dto);
            bool rateMatched = false;
            if (current != nullptr)
            {
                for (const uint16_t r : current->rates)
                {
                    if (static_cast<uint32_t>(r) == cmd.value)
                    {
                        rateMatched = true;
                        break;
                    }
                }
            }
            if (!rateMatched) return { "denied", reqId };
            return DispatchDisplayManagement(target, cmd, backend);
        }
        if (cmd.op == "probe")
        {
            const auto* target = FindByKey(cmd.key);
            if (!target || !detail::IsPhysicalDisplay(target->dto) || target->dto.builtin)
            {
                return { "denied", reqId };
            }
            return DispatchDisplayManagement(target, cmd, backend);
        }
        if (cmd.op == "identify")
        {
            const auto* target = FindByKey(cmd.key);
            if (!target || !detail::IsPhysicalDisplay(target->dto))
            {
                return { "denied", reqId };
            }
            return DispatchDisplayManagement(target, cmd, backend);
        }
        if (cmd.op == "mac" || cmd.op == "win" || cmd.op == "auto")
        {
            if (cmd.value == 0u) return { "denied", reqId };
            const auto* target = FindByKey(cmd.key);
            if (!target || target->dto.builtin || !detail::IsPhysicalDisplay(target->dto))
            {
                return { "denied", reqId };
            }
            bool portMatched = false;
            for (const auto& p : target->dto.ports)
            {
                if (p.code == cmd.value)
                {
                    portMatched = true;
                    break;
                }
            }
            if (!portMatched)
            {
                return { "denied", reqId };
            }
            return DispatchDisplayManagement(target, cmd, backend);
        }

        // G4 DDC tools ops (must resolve non-builtin physical display)
        if (cmd.op == "backend" ||
            cmd.op == "inches" ||
            cmd.op == "portAdd" ||
            cmd.op == "portEdit" ||
            cmd.op == "portRemove" ||
            cmd.op == "portReset" ||
            cmd.op == "learn" ||
            cmd.op == "savePort" ||
            cmd.op == "pull")
        {
            if (cmd.op == "backend" && cmd.value > 2u)
            {
                return { "denied", reqId };
            }
            const auto* target = FindByKey(cmd.key);
            if (!target || target->dto.builtin || !detail::IsPhysicalDisplay(target->dto))
            {
                return { "denied", reqId };
            }
            return DispatchDisplayManagement(target, cmd, backend);
        }

        // G4 Smart tools ops
        if (cmd.op == "test" ||
            cmd.op == "address" ||
            cmd.op == "bind" ||
            cmd.op == "move" ||
            cmd.op == "unbind" ||
            cmd.op == "adb" ||
            cmd.op == "ble" ||
            cmd.op == "discover" ||
            cmd.op == "pair" ||
            cmd.op == "deploy" ||
            cmd.op == "repair" ||
            cmd.op == "profileName" ||
            cmd.op == "forget")
        {
            const auto* target = FindByKey(cmd.key);
            if (!target || target->dto.builtin)
            {
                return { "denied", reqId };
            }
            if (cmd.op == "adb" || cmd.op == "ble")
            {
                if (cmd.value > 1u) return { "denied", reqId };
            }
            else if (cmd.op == "move")
            {
                if (cmd.value == 0u || cmd.value == cmd.key || !detail::IsPhysicalDisplay(target->dto))
                {
                    return { "denied", reqId };
                }
                const auto* source = FindByKey(cmd.value);
                if (!source || source->dto.builtin || !detail::IsPhysicalDisplay(source->dto))
                {
                    return { "denied", reqId };
                }
            }
            else if (cmd.op == "forget")
            {
                if (target->dto.detail.kind != "offline")
                {
                    return { "denied", reqId };
                }
            }
            return DispatchDisplayManagement(target, cmd, backend);
        }

        // Forward modular prefixes for M3-Win Waves 1-3 with rich GPUI result propagation.
        if (cmd.op.rfind("layout.", 0) == 0)
        {
            return { detail::NormalizeGpuiResult(backend.DispatchArrangementCommandResult(cmd)), reqId };
        }
        if (cmd.op.rfind("peer.", 0) == 0)
        {
            return { detail::NormalizeGpuiResult(backend.DispatchCollaborationCommandResult(cmd)), reqId };
        }
        if (cmd.op.rfind("audio.", 0) == 0)
        {
            return { detail::NormalizeGpuiResult(backend.DispatchAudioCommandResult(cmd)), reqId };
        }
        if (cmd.op.rfind("pref.", 0) == 0)
        {
            return { detail::NormalizeGpuiResult(backend.DispatchPreferencesCommandResult(cmd)), reqId };
        }

        return { "denied", reqId };
    }

    StableIdTable idTable_;
    uint32_t generation_{ 0u };
    uint64_t session_{ 0u };
    std::unordered_map<uint32_t, uint64_t> lastRequestByKey_;
    uint64_t maxRequestId_{ 0u };
    uint64_t pendingAck_{ 0u };
    std::string pendingResult_;
    bool baseOverflow_{ false };
    std::vector<BoundDisplay> displays_;
    std::vector<TopologyEntry> topology_;
};

} // namespace MiDisplay::GpuiIpc
