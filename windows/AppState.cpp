#include "pch.h"

#include "AppState.h"
#include "SharedDisplayNames.h"
#include "MacHandoffBinding.h"
#include "MacHandoffHardware.h"
#include "MacHandoffSession.h"
#include "RustAudioSyncBridge.h"
#include "Adb.h"
#include "AppLogger.h"
#include "Config.h"
#include "Device.h"
#include "FirewallHelper.h"
#include "LanScanner.h"
#include "TransferCapsuleHud.h"
#include "Util.h"
#include "Version.h"
#include "midisplay_core.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <future>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <utility>

namespace
{
    constexpr auto kVolumeHoldAfterRelease = std::chrono::milliseconds(1500);
    constexpr auto kVolumeHoldAfterApply = std::chrono::milliseconds(1500);
    constexpr auto kBacklightHoldAfterSet = std::chrono::milliseconds(1500);
    constexpr auto kStandbyAdbProbeInterval = std::chrono::seconds(60);

    wchar_t const* TransportDisplayName(BleProtocol::TransportKind kind) noexcept
    {
        return kind == BleProtocol::TransportKind::Bluetooth ? L"蓝牙" : L"ADB";
    }

    TrayProtocol::TransportChannel ToProtocolChannel(std::optional<BleProtocol::TransportKind> kind) noexcept
    {
        if (!kind) return TrayProtocol::TransportChannel::None;
        return *kind == BleProtocol::TransportKind::Bluetooth
            ? TrayProtocol::TransportChannel::Bluetooth
            : TrayProtocol::TransportChannel::Adb;
    }

    void CopyWideTruncated(wchar_t* dest, size_t destCount, std::wstring const& src) noexcept
    {
        if (!dest || destCount == 0) return;
        size_t copyLen = std::min(destCount - 1, src.size());
        if (copyLen > 0)
        {
            std::wmemcpy(dest, src.data(), copyLen);
        }
        dest[copyLen] = L'\0';
    }

    void CopyAsciiTruncated(char* dest, size_t destCount, std::string const& src) noexcept
    {
        if (!dest || destCount == 0) return;
        size_t copyLen = std::min(destCount - 1, src.size());
        if (copyLen > 0)
        {
            std::memcpy(dest, src.data(), copyLen);
        }
        dest[copyLen] = '\0';
    }

    TrayProtocol::PeerTransportKind ToTrayTransport(PeerLink::TransportKind kind) noexcept
    {
        switch (kind)
        {
        case PeerLink::TransportKind::Wired: return TrayProtocol::PeerTransportKind::Wired;
        case PeerLink::TransportKind::Wifi: return TrayProtocol::PeerTransportKind::Wifi;
        default: return TrayProtocol::PeerTransportKind::Unknown;
        }
    }

    // TopologyHello 的 "wired" / "wifi" / "unknown"（空串视为旧版未上报）
    TrayProtocol::PeerTransportKind ParseTransportTag(std::string const& tag) noexcept
    {
        if (tag == "wired") return TrayProtocol::PeerTransportKind::Wired;
        if (tag == "wifi") return TrayProtocol::PeerTransportKind::Wifi;
        return TrayProtocol::PeerTransportKind::Unknown;
    }

    char const* TransportTag(PeerLink::TransportKind kind) noexcept
    {
        switch (kind)
        {
        case PeerLink::TransportKind::Wired: return "wired";
        case PeerLink::TransportKind::Wifi: return "wifi";
        default: return "unknown";
        }
    }

    char const* BleStatusTag(BleStatus status) noexcept
    {
        switch (status)
        {
        case BleStatus::Stopped: return "Stopped";
        case BleStatus::Waiting: return "Waiting";
        case BleStatus::Unavailable: return "Unavailable";
        case BleStatus::PoweredOff: return "PoweredOff";
        case BleStatus::PermissionDenied: return "PermissionDenied";
        case BleStatus::Scanning: return "Scanning";
        case BleStatus::Connecting: return "Connecting";
        case BleStatus::Authenticating: return "Authenticating";
        case BleStatus::Ready: return "Ready";
        case BleStatus::Retrying: return "Retrying";
        case BleStatus::AuthFailed: return "AuthFailed";
        case BleStatus::InvalidToken: return "InvalidToken";
        default: return "Unknown";
        }
    }

    std::string FormatOptInt(std::optional<int> value)
    {
        return value.has_value() ? std::to_string(*value) : std::string("-");
    }

    std::string ShortDisplayKeyUid(std::wstring const& stableKey)
    {
        if (stableKey.empty()) return "-";
        std::string utf8 = Util::WideToUtf8(stableKey);
        if (utf8.empty()) return "-";
        auto upperPos = utf8.find("UID");
        if (upperPos == std::string::npos)
        {
            upperPos = utf8.find("uid");
        }
        if (upperPos != std::string::npos)
        {
            size_t end = upperPos;
            while (end < utf8.size() && utf8[end] != '#' && utf8[end] != '\\' && utf8[end] != '/')
            {
                ++end;
            }
            if (end > upperPos)
            {
                return utf8.substr(upperPos, end - upperPos);
            }
        }
        if (utf8.size() > 24)
        {
            return ".." + utf8.substr(utf8.size() - 22);
        }
        return utf8;
    }

    std::string FormatPortHostsCompact(std::unordered_map<int, BleProtocol::ConnectedHostOS> const& portHosts)
    {
        if (portHosts.empty()) return "-";
        std::vector<std::pair<int, BleProtocol::ConnectedHostOS>> sorted(portHosts.begin(), portHosts.end());
        std::sort(sorted.begin(), sorted.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
        std::string out;
        for (size_t i = 0; i < sorted.size(); ++i)
        {
            if (i > 0) out.push_back(',');
            out += std::to_string(sorted[i].first);
            out.push_back(':');
            out += BleProtocol::HostOsToString(sorted[i].second);
        }
        return out;
    }

    std::string FormatPortSetCompact(std::unordered_set<int> const& ports)
    {
        if (ports.empty()) return "-";
        std::vector<int> sorted(ports.begin(), ports.end());
        std::sort(sorted.begin(), sorted.end());
        std::string out;
        for (size_t i = 0; i < sorted.size(); ++i)
        {
            if (i > 0) out.push_back(',');
            out += std::to_string(sorted[i]);
        }
        return out;
    }

    std::string FormatTargetAvailabilityTag(OffHostDisconnect::TargetAvailability avail, int32_t probeStatus)
    {
        switch (avail)
        {
        case OffHostDisconnect::TargetAvailability::Available:
            return "avail";
        case OffHostDisconnect::TargetAvailability::Unavailable:
            return "unavail";
        case OffHostDisconnect::TargetAvailability::QueryFailed:
        default:
            return "qfail(" + std::to_string(probeStatus) + ")";
        }
    }

    std::string FormatLayoutDisplaysBrief(std::vector<PeerProtocol::UnifiedDisplayPlacement> const& displays)
    {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(1) << "[";
        for (size_t i = 0; i < displays.size(); ++i)
        {
            if (i > 0) oss << ", ";
            auto const& d = displays[i];
            std::string shortKey = d.displayKey;
            if (shortKey.size() > 36)
            {
                shortKey = shortKey.substr(0, 36) + "..";
            }
            oss << (d.hostOs.empty() ? "?" : d.hostOs)
                << ":" << shortKey
                << "@(" << d.xMm << "," << d.yMm << ")";
        }
        oss << "]";
        return oss.str();
    }

    // 汇总本机 Peer 拓扑的真实可见签名（displayKey|isActive|smartMonitorId + smartPortClaims），
    // 用于防无头护栏保活导致 CCD 未变更或端口锁/软断开变化时依然即时触发对端拓扑与画布同步。
    std::string BuildPeerTopologyVisibilitySignature(PeerProtocol::PeerHostTopology const& topo)
    {
        std::string sig;
        sig.reserve(topo.displays.size() * 48 + topo.smartPortClaims.size() * 24);
        for (auto const& d : topo.displays)
        {
            sig.append(d.displayKey);
            sig.push_back('|');
            sig.push_back(d.isActive ? '1' : '0');
            sig.push_back('|');
            sig.append(d.smartMonitorId);
            sig.push_back(';');
        }
        if (!topo.smartPortClaims.empty())
        {
            sig.append("#claims:");
            for (auto const& c : topo.smartPortClaims)
            {
                sig.append(c.smartMonitorId);
                sig.push_back('|');
                sig.append(std::to_string(c.port));
                sig.push_back('|');
                sig.append(c.hostOs);
                sig.push_back('|');
                sig.push_back(c.softDisconnected ? '1' : '0');
                sig.push_back(';');
            }
        }
        return sig;
    }

    // 本机活跃物理网卡端点（TopologyHello.advertisedEndpoints）：GetAdaptersAddresses 有一定开销，
    // 而 BuildLocalPeerTopology 在布局计算中被频繁调用，故带 1s TTL 缓存；网卡变化回调会主动失效。
    std::mutex g_advertisedEndpointsMutex;
    std::vector<PeerProtocol::PeerAdvertisedEndpoint> g_advertisedEndpointsCache;
    std::chrono::steady_clock::time_point g_advertisedEndpointsStamp{};

    void InvalidateAdvertisedEndpointsCache()
    {
        std::lock_guard<std::mutex> lock(g_advertisedEndpointsMutex);
        g_advertisedEndpointsStamp = std::chrono::steady_clock::time_point{};
    }

    // 有线优先、IPv6 fe80:: 在前（LanScanner::ActivePeerEndpoints 已排序）；ip 为裸地址（无 %scope）
    std::vector<PeerProtocol::PeerAdvertisedEndpoint> LocalAdvertisedEndpoints()
    {
        auto const now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(g_advertisedEndpointsMutex);
            if (g_advertisedEndpointsStamp.time_since_epoch().count() != 0
                && (now - g_advertisedEndpointsStamp) < std::chrono::seconds(1))
            {
                return g_advertisedEndpointsCache;
            }
        }
        std::vector<PeerProtocol::PeerAdvertisedEndpoint> out;
        for (auto const& ep : LanScanner::ActivePeerEndpoints())
        {
            PeerProtocol::PeerAdvertisedEndpoint adv{};
            adv.ip = ep.ip;
            adv.family = ep.family;
            adv.transport = ep.isWired ? "wired" : "wifi";
            adv.isLinkLocal = ep.isLinkLocal;
            out.push_back(std::move(adv));
        }
        std::lock_guard<std::mutex> lock(g_advertisedEndpointsMutex);
        g_advertisedEndpointsCache = out;
        g_advertisedEndpointsStamp = now;
        return out;
    }

    constexpr auto kBacklightWriteDebounce = std::chrono::milliseconds(250);
    // 面板滑块拖动期间高频 SetBacklight / SetVolume 的尾次合并窗口（远小于 UI ~80ms 发送节拍，保证平滑跟手）
    constexpr auto kSliderDragDebounce = std::chrono::milliseconds(40);
    // 同端口 PORT_HOST claim 节流（与 macOS 对齐），阻断 STATE -> claim -> STATE 乒乓风暴
    constexpr auto kPortHostClaimThrottle = std::chrono::seconds(9);
    // BLE 主通道周期 STATE 拉取最小间隔（略小于 10s 轮询节拍，节拍内幂等去重）
    constexpr auto kBleStatePollInterval = std::chrono::seconds(8);
    // BLE 粘性迟滞阈值：BLE 当前为主通道时仅在平滑延迟 > 350ms 才考虑切 ADB；ADB 为主恢复回切 BLE 时要求 BLE <= 250ms
    constexpr int kBleDegradedWhilePrimaryMs = 350;
    constexpr int kBleDegradedWhileRecoveringMs = 250;
    constexpr int kAdbAdvantageMs = 150;

    // EWMA 平滑：0.7 * prev + 0.3 * sample；sample 缺失且 resetWhenMissing 时清空
    void ApplyLatencySample(
        std::optional<double>& smoothed,
        std::optional<int>& latency,
        std::optional<int> sample,
        bool resetWhenMissing = false)
    {
        if (!sample)
        {
            if (resetWhenMissing)
            {
                smoothed.reset();
                latency.reset();
            }
            return;
        }
        smoothed = smoothed ? (0.7 * *smoothed + 0.3 * static_cast<double>(*sample)) : static_cast<double>(*sample);
        latency = std::max(1, static_cast<int>(std::lround(*smoothed)));
    }

    // 按显示器端口能力掩码生成可参与归属判定的物理端口（mask 为 0 视为默认 0x07，不含幽灵 USB-C 30）
    std::vector<int> SupportedPortsFromMask(uint8_t mask)
    {
        std::vector<int> ports;
        for (int id : { 29, 23, 24, 30 })
        {
            if (BleProtocol::IsSourceSupportedByMask(id, mask)) ports.push_back(id);
        }
        return ports;
    }

    RECT ToRect(SystemDisplay::Rect const& rect) noexcept
    {
        return RECT{ rect.left, rect.top, rect.right, rect.bottom };
    }

    // 枚举并按"内置屏优先 → 主屏优先 → 坐标稳定顺序"排序，同时计算左/中/右（上/中/下）空间方位标签
    std::vector<SystemDisplay::DisplayInfo> EnumerateSortedDisplays()
    {
        auto displays = SystemDisplay::EnumerateActiveDisplays();
        std::stable_sort(displays.begin(), displays.end(), SystemDisplay::CompareAllDisplayOrder);
        SystemDisplay::PopulateSpatialTags(displays);
        return displays;
    }

    std::wstring ScreenBadge(int screenIndex, std::wstring const& spatialTag)
    {
        std::wstring badge = L"屏幕 " + std::to_wstring(screenIndex);
        if (!spatialTag.empty()) badge += L" · " + spatialTag;
        return badge;
    }

    double QueryDpiScaleForDisplayRect(SystemDisplay::Rect const& bounds) noexcept
    {
        POINT center{ (bounds.left + bounds.right) / 2, (bounds.top + bounds.bottom) / 2 };
        HMONITOR mon = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
        if (mon)
        {
            using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
            static GetDpiForMonitorFn s_fn = []() -> GetDpiForMonitorFn {
                HMODULE shcore = GetModuleHandleW(L"Shcore.dll");
                if (!shcore) shcore = LoadLibraryW(L"Shcore.dll");
                if (!shcore) return nullptr;
                return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
            }();
            if (s_fn)
            {
                UINT dx = 96, dy = 96;
                if (SUCCEEDED(s_fn(mon, 0, &dx, &dy)) && dx > 0)
                {
                    return static_cast<double>(dx) / 96.0;
                }
            }
        }
        return 1.0;
    }
}

// One hardware transaction owns the relevant inputs until it has verified
// release and rollback. No MonitorEntry or HWND is dereferenced on the worker.
struct AppState::HandoffJob : MacHandoff::Watch
{
    explicit HandoffJob(bool remote) : Watch(remote) {}
    MacHandoff::Plan plan;
    MacHandoffHardware::Target target, holder;
    MacHandoff::ControlIdentity targetIdentity;
    MacHandoff::Result result{ MacHandoff::Result::Failed };
    std::string id, displayKey, peer, profileId;
    std::string rescueRequest;
    uint64_t session{}, revision{};
    uint32_t key{}, cancelId{};
    bool layoutDirty{}; // tray thread only
    std::atomic<int> original{ 0 };
    int firstSource{}; // worker only until joined
    std::function<void(std::string_view)> announce;
    MacHandoff::Step Advance(std::string_view ack)
    {
        if (!Ready()) return MacHandoff::Step::None;
        announce(ack);
        return WaitCommand();
    }
    std::optional<int> ReadSource(bool held)
    {
        if (held && !holder.Available()) return std::nullopt;
        auto source = MacHandoffHardware::ReadSource(held ? holder : target);
        if (!held && !firstSource && source) firstSource = *source;
        return source;
    }
    void SaveOriginal(int input) { original = input; }
    bool SwitchVerified(int source) { return MacHandoffHardware::SwitchSource(target, source); }
    bool Hold(int input, int millis)
    {
        if (plan.holderSource && !StartLease(millis)) return false;
        return MacHandoffHardware::Hold(holder, input, millis);
    }
    bool Release(int input) { return MacHandoffHardware::Release(holder, input); }
    bool Pulse(int input, int millis) { return MacHandoffHardware::Pulse(target, input, millis); }
};

namespace
{
    using MacHandoff::HasHandoffEndpoint;
    using MacHandoff::HandoffInput;

    template<class Entry>
    MacHandoff::ControlLinks HandoffLinks(Entry const& entry)
    {
        return MacHandoff::Reachable(entry.profile, entry.bleHealth.online && entry.bleStatus == BleStatus::Ready,
                                     entry.adbHealth.online);
    }
}

std::string AppState::HardwareDisplayKey(MonitorEntry const& entry) const
{
    auto const& live = entry.isAutoSoftDisconnected ? entry.pinnedDisplayKey : entry.physicalDisplayKey;
    auto const& key = !entry.profile.linkedDisplayKey.empty() ? entry.profile.linkedDisplayKey : live;
    if (key.empty() || (!entry.profile.linkedDisplayKey.empty() && !live.empty()
        && !OffHostDisconnect::Detail::DisplayKeysEqual(entry.profile.linkedDisplayKey, live)))
        return {};
    auto encoded = Util::WideToUtf8(key);
    return DisplayHandoff::ValidKey(encoded) ? encoded : std::string{};
}

AppState::HardwareInputSnapshot AppState::GetHardwareInputs() const
{
    HardwareInputSnapshot snapshot;
    snapshot.busy = m_handoff != nullptr;
    snapshot.status = m_handoffStatus;
    if (m_handoff && m_handoff->plan.toMac) snapshot.cancelId = m_handoff->cancelId;
    for (auto const& entry : m_monitors)
    {
        if (!entry->handoffKey || !entry->profile.HasAnyTransport() || entry->isSyntheticExternal) continue;
        DisplayHandoff::Panel p;
        p.key = entry->handoffKey;
        p.name = Util::WideToUtf8(EntryName(*entry));
        p.displayKey = HardwareDisplayKey(*entry);
        for (auto const& group : m_physicalTopology.mergedGroups)
            if (group.sharedName && HasHandoffEndpoint(group.endpointKeys, LocalPeerHostId(), p.displayKey))
            {
                p.name = *group.sharedName;
                break;
            }
        if (!DisplayIdentify::ValidText(p.name, 1024)) p.name = "智能显示器";
        p.source = static_cast<uint32_t>(entry->currentSource.value_or(0));
        p.localSource = static_cast<uint32_t>(entry->pinnedLocalPort.value_or(
            entry->lockedLocalPort.value_or(entry->profile.lastKnownLocalPort.value_or(0))));
        if (!DisplayHandoff::ValidSource(p.localSource)) p.localSource = 0;
        if (!DisplayHandoff::ValidSource(p.source)) p.source = 0;
        // Video, Bluetooth and ADB are independent. Losing the Windows
        // desktop path does not invalidate an authenticated control link.
        // Legacy firmware can reach Ready without returning a short ID.
        // Advertise BLE only when the same session can be pinned for a job.
        auto const links = HandoffLinks(*entry);
        p.online = entry->selection.primary.has_value() || links.adb
            || (links.bluetooth && m_bleManager
                && m_bleManager->BindHandoff(entry->profile.id, entry->profile.bleDeviceId));
        for (auto source : SupportedPortsFromMask(entry->supportedInputsMask))
            p.inputs.push_back(static_cast<uint32_t>(source));
        snapshot.panels.push_back(std::move(p));
        if (snapshot.panels.size() == DisplayHandoff::kMaxPanels) break;
    }
    return snapshot;
}

bool AppState::CanHandoff() const
{
    return !m_shutdownPrepared && m_peerLink && m_peerState.paired && m_peerState.controlConnected
        && m_handoffSession && m_handoffSession == m_lastPeerControlSessionGen
        && m_peerTopology && m_peerTopology->supportsDisplayHandoff && m_peerTopology->os == "macos"
        && !m_peerState.peerHostId.empty() && m_peerTopology->hostId == m_peerState.peerHostId
        && m_peerLink->IsCurrentSession(false, m_handoffSession);
}

bool AppState::SendHandoff(DisplayHandoff::Frame const& frame)
{
    if (!CanHandoff()) return false;
    auto const payload = DisplayHandoff::Encode(frame);
    return payload && m_peerLink->SendDisplayHandoff(*payload, m_handoffSession, m_peerState.peerHostId);
}

void AppState::PublishHardwareInputs(bool force)
{
    if (!CanHandoff()) return;
    auto panels = GetHardwareInputs().panels;
    if (!force && panels == m_lastHardwarePanels) return;
    DisplayHandoff::Frame catalog{};
    catalog.kind = "catalog";
    catalog.panels = std::move(panels);
    if (SendHandoff(catalog)) m_lastHardwarePanels = std::move(catalog.panels);
}

void AppState::ReceiveHandoff(DisplayHandoff::Frame const& f)
{
    if (!CanHandoff()) return;
    if (f.kind == "list") { PublishHardwareInputs(true); return; }
    if (f.kind == "request" || f.kind == "rebuild")
    {
        // Never replay even a completed action. Bound memory per control session.
        auto const token = PhysicalTopology::Detail::ToAsciiLower(f.id);
        if (m_handoffRequests.contains(token)) return;
        bool const ok = m_handoffRequests.size() < 4096 && m_handoffRequests.insert(token).second
            && (f.kind == "rebuild"
                ? StartHardwareInput(f.key, f.source, f.id, false, &f)
                : ExecuteDirectHardwareSwitch(f.key, f.source, f.id));
        if (!ok) SendHandoff({ "failed", f.id });
        return;
    }
    if (!m_handoff || m_handoff->session != m_handoffSession || f.id != m_handoff->id) return;
    if (DisplayHandoff::RebuildCommand(f.kind) && m_handoff->plan.holderSource)
    {
        if (!m_peerTopology->supportsRebuildProxy || m_physicalTopology.revision != m_handoff->revision)
            m_handoff->Cancel();
        else m_handoff->Submit(f.kind);
        return;
    }
    if (f.kind == "cancel") CancelHardwareInput(m_handoff->cancelId);
    if (f.kind == "state")
        m_handoff->Observe({ f.hdmi, f.dp, f.external, f.builtin,
            PhysicalTopology::Detail::ToAsciiLower(f.hdmiKey), PhysicalTopology::Detail::ToAsciiLower(f.dpKey) });
}

bool AppState::CancelHardwareInput(uint32_t cancelId)
{
    if (!m_handoff || !cancelId || m_handoff->cancelId != cancelId || !m_handoff->plan.toMac
        || !m_handoff->Cancel()) return false;
    m_handoffStatus = "正在取消并恢复原输入…";
    Notify();
    return true;
}

bool AppState::SwitchHardwareInput(uint32_t key, uint32_t source)
{
    return ExecuteDirectHardwareSwitch(key, source, {});
}

void AppState::SyncPhysicalTopologyAfterSmartSwitch(MonitorEntry const& entry, int sourceId)
{
    if (m_physicalTopology.mergedGroups.empty() || !BleProtocol::IsValidSourceId(sourceId)) return;
    ArmSwitchOsLayoutSuppression(6000ULL);
    auto const localHost = LocalPeerHostId();
    if (localHost.empty()) return;

    std::vector<std::string> candidateKeys;
    auto addKey = [&](std::wstring const& rawW) {
        if (rawW.empty()) return;
        auto utf8 = Util::WideToUtf8(rawW);
        if (!utf8.empty()) candidateKeys.push_back(std::move(utf8));
    };
    addKey(entry.profile.linkedDisplayKey);
    addKey(entry.physicalDisplayKey);
    addKey(entry.pinnedDisplayKey);
    if (candidateKeys.empty()) return;

    int const localPort = entry.pinnedLocalPort.value_or(
        entry.lockedLocalPort.value_or(entry.profile.lastKnownLocalPort.value_or(0)));
    bool const sourceIsLocal = (localPort != 0 && localPort == sourceId)
        || (entry.portHosts.contains(sourceId) && entry.portHosts.at(sourceId) == BleProtocol::ConnectedHostOS::Win);
    bool const sourceIsPeer = !sourceIsLocal
        && ((localPort != 0 && localPort != sourceId)
            || (entry.portHosts.contains(sourceId) && entry.portHosts.at(sourceId) == BleProtocol::ConnectedHostOS::Mac)
            || entry.peerClaimedPorts.contains(sourceId));

    auto next = m_physicalTopology;
    bool updated = false;
    for (auto& group : next.mergedGroups)
    {
        bool matchesGroup = false;
        for (auto const& key : candidateKeys)
        {
            if (HasHandoffEndpoint(group.endpointKeys, localHost, key))
            {
                matchesGroup = true;
                break;
            }
        }
        if (!matchesGroup) continue;

        size_t hdmiPortCount = 0;
        for (auto const& p : group.ports)
        {
            if (p.hostId && !p.hostId->empty() && p.kind == "hdmi") ++hdmiPortCount;
        }

        PeerProtocol::PhysicalPortEntry const* selected = nullptr;
        for (auto const& p : group.ports)
        {
            if (!p.hostId || p.hostId->empty()) continue;
            bool const portIsLocal = (*p.hostId == localHost);
            int const exact = HandoffInput(p.kind, p.label, entry.supportedInputsMask,
                portIsLocal ? localPort : 0);
            bool portMatches = (exact == sourceId);
            if (!portMatches && !exact && p.kind == "hdmi" && MacHandoff::IsHdmi(sourceId))
            {
                if (hdmiPortCount == 1) portMatches = true;
                else if (portIsLocal && sourceIsLocal) portMatches = true;
                else if (!portIsLocal && sourceIsPeer) portMatches = true;
            }
            if (!portMatches) continue;
            if (selected)
            {
                // Prefer the port whose host matches sourceIsLocal / sourceIsPeer
                bool const selLocal = selected->hostId && *selected->hostId == localHost;
                if ((sourceIsLocal && portIsLocal && !selLocal)
                    || (sourceIsPeer && !portIsLocal && selLocal))
                {
                    selected = &p;
                }
                else
                {
                    selected = nullptr;
                    break;
                }
            }
            else
            {
                selected = &p;
            }
        }

        if (selected && (selected->portId != group.activePortId || next.manualAttributionOnly))
        {
            group.activePortId = selected->portId;
            next = PhysicalTopology::Detail::BumpRevision(
                std::move(next), localHost, CanonicalNowMs(), /*manualAttributionOnly=*/false);
            m_lastReconciledTopologyRevision = next.revision;
            CommitPhysicalTopology(std::move(next), /*broadcastToPeer=*/true);
            updated = true;
        }
        break;
    }
    (void)updated;
}

bool AppState::ExecuteDirectHardwareSwitch(uint32_t key, uint32_t source, std::string const& requestId)
{
    if (!key || !DisplayHandoff::ValidSource(source) || m_shutdownPrepared || m_calibrationActive || m_handoff)
        return false;
    auto found = std::find_if(m_monitors.begin(), m_monitors.end(),
        [key](auto const& e) { return e->handoffKey == key; });
    if (found == m_monitors.end()) return false;
    auto entry = *found;
    auto const requested = static_cast<int>(source);
    if (entry->isSyntheticExternal
        || !BleProtocol::IsSourceSupportedByMask(requested, entry->supportedInputsMask))
        return false;
    if (!entry->selection.primary && !entry->profile.HasValidAdb()) return false;

    uint64_t const reqSession = m_handoffSession;
    std::string const reqPeer = m_peerState.peerHostId;
    auto weakSelf = weak_from_this();
    SourceSwitchCallback done = [weakSelf, requestId, reqSession, reqPeer](bool ok, int) {
        auto self = weakSelf.lock();
        if (!self || self->m_shutdownPrepared) return;
        self->m_handoffStatus = ok ? "显示器已确认切源" : "未能切换，请检查显示器的蓝牙或无线 ADB 连接";
        if (!requestId.empty() && self->m_handoffSession == reqSession && self->m_peerState.peerHostId == reqPeer)
        {
            self->SendHandoff({ ok ? "done" : "failed", requestId });
        }
        if (!ok)
        {
            self->NotifyUser(2u, L"显示器切换未完成", Util::Utf8ToWide(self->m_handoffStatus), 1u);
        }
        self->Notify();
    };

    m_handoffStatus = "正在切换硬件输入…";
    ArmSwitchOsLayoutSuppression(6000ULL);
    if (entry->selection.primary)
    {
        SwitchSourceForEntry(entry, requested, /*syncPhysicalTopology=*/true, std::move(done));
    }
    else
    {
        ClearScreenOffForExternalWake(*entry);
        uint64_t const switchGen = ++entry->sourceSwitchGeneration;
        entry->pendingLocalSwitchTarget = requested;
        entry->pendingLocalSwitchExpiresAt = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        ReconcileOffHostDisconnect();
        SwitchSourceViaAdb(entry, requested, /*allowBleFallback=*/false, switchGen,
            /*syncPhysicalTopology=*/true, std::move(done));
    }
    Notify();
    return true;
}

bool AppState::StartHardwareInput(uint32_t key, uint32_t source, std::string const& requestId,
                                  bool confirmedMac, DisplayHandoff::Frame const* rebuild)
{
    if (!key || !DisplayHandoff::ValidSource(source) || m_shutdownPrepared || m_calibrationActive) return false;
    // Non-rebuild switches always use the direct, battle-tested SwitchSourceForEntry path.
    if (!rebuild)
    {
        return ExecuteDirectHardwareSwitch(key, source, requestId);
    }
    // A rejected rebuild must never fall through to a direct hardware switch.
    if (m_handoff || !CanHandoff() || !m_peerTopology->supportsRebuildProxy) return false;
    auto found = std::find_if(m_monitors.begin(), m_monitors.end(),
        [key](auto const& e) { return e->handoffKey == key; });
    if (found == m_monitors.end()) return false;
    auto const& entry = **found;
    auto const requested = static_cast<int>(source);
    for (auto const& e : m_monitors)
        if (e->pendingLocalSwitchTarget && e->pendingLocalSwitchExpiresAt > std::chrono::steady_clock::now())
            return false;
    if (entry.isSyntheticExternal || !BleProtocol::IsSourceSupportedByMask(requested, entry.supportedInputsMask))
        return false;
    // Freeze authenticated transports on the tray thread. No monitor pointers,
    // mutable settings or UI dispatch are needed for rollback during shutdown.
    auto bind = [this](MonitorEntry const& e, MacHandoffHardware::Target& control) {
        auto const links = HandoffLinks(e);
        if (links.bluetooth && m_bleManager)
            control.ble = m_bleManager->BindHandoff(e.profile.id, e.profile.bleDeviceId);
        if (links.adb || (control.ble && e.profile.HasValidAdb()))
        {
            if (auto addr = e.profile.NormalizedAdbAddress()) control.address = *addr;
        }
        return control.Available();
    };
    (void)confirmedMac;
    bool const toMac = true;
    if (!CanHandoff()) return false;

    auto job = std::make_shared<HandoffJob>(toMac);
    job->key = key;
    job->profileId = entry.profile.id;
    job->cancelId = ++m_nextHandoffKey;
    job->session = m_handoffSession;
    job->peer = m_peerState.peerHostId;
    job->revision = m_physicalTopology.revision;
    job->id = requestId.empty() ? Config::GenerateId() : requestId;
    std::erase(job->id, '-');
    job->displayKey = HardwareDisplayKey(entry);
    job->targetIdentity = MacHandoff::Identity(entry.profile);
    if (!bind(entry, job->target)) return false;
    job->plan = { requested, toMac, entry.lastVerifiedReturnInput, {}, {} };
    if (!job->plan.rescue)
        job->plan.rescue = entry.pinnedLocalPort.value_or(entry.lockedLocalPort.value_or(
            entry.profile.lastKnownLocalPort.value_or(0)));
    if (rebuild)
    {
        if (entry.isSyntheticExternal || job->displayKey.empty()) return false;
        job->plan.holderSource = static_cast<int>(rebuild->holderSource);
        auto const current = GetHardwareInputs().panels;
        auto advertised = [&](uint32_t handle) -> int {
            auto const live = std::find_if(current.begin(), current.end(), [&](auto const& p) { return p.key == handle; });
            if (live == current.end() || !live->online || !std::any_of(m_lastHardwarePanels.begin(),
                m_lastHardwarePanels.end(), [&](auto const& p) { return p.SameInputs(*live); })) return 0;
            return static_cast<int>(live->source);
        };
        job->plan.catalogSource = advertised(key);
        if (!job->plan.catalogSource || advertised(rebuild->holderKey) != job->plan.holderSource) return false;
    }
    // Match the other monitor by confirmed endpoints, never by order, model,
    // current HDMI number, screen orientation, or "the only other profile".
    for (auto const& candidate : m_monitors)
    {
        if (candidate->isSyntheticExternal || !candidate->profile.HasAnyTransport()) continue;
        auto const identity = MacHandoff::Identity(candidate->profile);
        bool const isTarget = candidate->handoffKey == key;
        if (!isTarget && (candidate->profile.id == job->profileId || identity.Overlaps(job->targetIdentity)))
            return false;
        if (!toMac) continue;
        auto const local = HardwareDisplayKey(*candidate);
        bool const isHolder = rebuild && candidate->handoffKey == rebuild->holderKey;
        if (rebuild)
        {
            if (!isTarget && !isHolder) continue;
            int const input = isTarget ? requested : job->plan.holderSource;
            if (local.empty() || !HandoffLinks(*candidate).Online()
                || candidate->pinnedLocalPort.value_or(candidate->lockedLocalPort.value_or(
                    candidate->profile.lastKnownLocalPort.value_or(0))) == input) return false;
            if (auto it = candidate->portHosts.find(input); it != candidate->portHosts.end()
                && it->second == BleProtocol::ConnectedHostOS::Win) return false;
            for (auto const& other : m_monitors)
            {
                if (other == candidate || other->isSyntheticExternal || !other->profile.HasAnyTransport()) continue;
                if (other->profile.id == candidate->profile.id || identity.Overlaps(MacHandoff::Identity(other->profile))
                    || PhysicalTopology::Detail::ToAsciiLower(Util::WideToUtf8(other->profile.linkedDisplayKey))
                        == PhysicalTopology::Detail::ToAsciiLower(local)) return false;
            }
        }
        if (local.empty()) continue;
        if (!isTarget && PhysicalTopology::Detail::ToAsciiLower(local)
            == PhysicalTopology::Detail::ToAsciiLower(job->displayKey)) return false;
        auto const endpoint = MacHandoff::MacEndpoint(m_physicalTopology, LocalPeerHostId(), local,
            job->peer, candidate->supportedInputsMask, job->plan, isTarget);
        if (!endpoint) return false;
        if (endpoint->empty()) continue;
        if (isTarget) job->plan.targetKey = *endpoint;
        else
        {
            if (job->holder.Available() || !bind(*candidate, job->holder)) return false;
            job->plan.heldKey = *endpoint;
        }
    }
    if (rebuild)
    {
        if (!job->holder.Available() || job->plan.heldKey == job->plan.targetKey) return false;
        job->announce = [weak = weak_from_this(), dispatch = m_dispatch,
                         pending = std::weak_ptr<HandoffJob>(job)](std::string_view ack) {
            dispatch([weak, pending, kind = std::string(ack)] {
                auto active = pending.lock();
                if (!active) return;
                auto app = weak.lock();
                if (!app || app->m_handoff != active || active->session != app->m_handoffSession
                    || !app->CanHandoff() || !app->m_peerTopology->supportsRebuildProxy
                    || active->revision != app->m_physicalTopology.revision
                    || !active->Arm(kind) || !app->SendHandoff({ kind, active->id }))
                    active->Cancel();
            });
        };
    }
    if (toMac && requestId.empty() && (m_handoffRequests.size() >= 4096
        || !m_handoffRequests.insert(PhysicalTopology::Detail::ToAsciiLower(job->id)).second)) return false;
    if (toMac && !SendHandoff({ "begin", job->id, key, source })) return false;
    for (auto const& e : m_monitors)
    {
        if (e->isSyntheticExternal) continue;
        ++e->sourceSwitchGeneration;
        e->pendingLocalSwitchTarget.reset();
    }
    m_handoff = job;
    m_handoffStatus = toMac ? "等待 Mac 确认显示器，必要时将重建显示拓扑…" : "正在切换硬件输入…";
    try
    {
        m_handoffThread = std::thread([job, weak = weak_from_this(), dispatch = m_dispatch] {
            job->result = job->plan.holderSource ? MacHandoff::Run<true>(*job, job->plan)
                                                : MacHandoff::Run(*job, job->plan);
            dispatch([weak, job] {
                if (auto app = weak.lock()) app->FinishHardwareInput(job);
            });
        });
    }
    catch (...)
    {
        m_handoff.reset();
        m_handoffStatus = "未能启动硬件切换";
        if (requestId.empty() && toMac) SendHandoff({ "failed", job->id });
        return false;
    }
    Notify();
    return true;
}

void AppState::FinishHardwareInput(std::shared_ptr<HandoffJob> const& job)
{
    if (job != m_handoff || m_shutdownPrepared) return;
    if (m_handoffThread.joinable()) m_handoffThread.join();
    using Result = MacHandoff::Result;
    bool const done = job->result == Result::Done;
    bool const restored = job->result == Result::Restored;
    bool const sameSession = m_handoffSession == job->session && m_peerState.peerHostId == job->peer;
    if (sameSession)
    {
        SendHandoff({ MacHandoff::WireResult(job->result), job->id });
        if (!job->rescueRequest.empty())
            SendHandoff({ restored ? "done" : "failed", job->rescueRequest });
    }
    switch (job->result)
    {
    case Result::Failed: m_handoffStatus = "无法确认接线、原输入或控制通道，已停止切换"; break;
    case Result::Restored: m_handoffStatus = "已恢复显示器原输入"; break;
    case Result::Uncertain: m_handoffStatus = "未能确认原输入已恢复，请在硬件切源中选择原接口"; break;
    case Result::Done: m_handoffStatus = job->plan.toMac ? "Mac 已确认接管" : "显示器已确认切源"; break;
    }
    // Ignore the final delayed WM_DISPLAYCHANGE as a user layout edit too.
    ArmSwitchOsLayoutSuppression(6000ULL);
    m_handoff.reset();
    MiDisplay::AppLogger::Shared().Info(
        std::string("Display handoff ") + MacHandoff::WireResult(job->result), MiDisplay::LogCategory::Topology);
    if (!done) NotifyUser(2u, L"显示器切换未完成", Util::Utf8ToWide(m_handoffStatus), 1u);

    std::shared_ptr<MonitorEntry> matched;
    for (auto const& e : m_monitors)
    {
        // Session changes rotate public handles, not local device identity.
        if (e->profile.id != job->profileId || MacHandoff::Identity(e->profile) != job->targetIdentity
            || HardwareDisplayKey(*e) != job->displayKey) continue;
        matched = e;
        break;
    }
    if (auto e = matched)
    {
        if (job->plan.toMac && job->original && job->original != job->plan.target
            && (job->firstSource == job->original || restored)
            && HardwareDisplayKey(*e) == job->displayKey)
            e->lastVerifiedReturnInput = job->original;
        if (done || restored)
        {
            e->currentSource = done ? job->plan.target : job->original.load();
            if (done && job->plan.toMac)
                MaybeNotifySoftKvmAfterSwitchAway(*e, job->plan.target, false);
            else if (e->isAutoSoftDisconnected && !e->pinnedDisplayKey.empty()
                && e->currentSource == e->pinnedLocalPort)
                SetDisplaySoftDisconnectedByKey(e->pinnedDisplayKey, false, false);
        }
        if (job->result == Result::Uncertain) e->currentSource.reset();
        SchedulePostSwitchPortHostReconcile(e);
    }
    // Commit the selected port only after confirmation. Never set manualAttributionOnly=true
    // on a real hardware switch, or Mac will skip OS soft-disconnect and retain ghost displays.
    if (done && matched && sameSession && m_physicalTopology.revision == job->revision)
    {
        SyncPhysicalTopologyAfterSmartSwitch(*matched, job->plan.target);
    }
    RefreshPhysicalDisplays();
    ReconcileOffHostDisconnect();
    if (job->layoutDirty && sameSession)
        SyncLocalOsLayoutChangeToUnified(/*refreshLocalPositionsFromOs=*/false, "hardware_handoff");
    if (m_pendingOsProjectionAfterConvergence)
    {
        ScheduleOrRunConvergedOsProjection("handoff_end");
    }
    Notify();
}

AppState::AppState(Dispatch dispatch) : m_dispatch(std::move(dispatch))
{
    m_hostId = Config::HostId();
    m_hotkeyConfig = Config::LoadHotkeys();
    for (auto action : Hotkeys::kAllHotkeyActions)
    {
        if (Hotkeys::IsInputSwitchAction(action))
        {
            m_hotkeyConfig.ClearBinding(action);
        }
    }
    m_showPictureControls = Config::ShowPictureControlsInPanel();
    m_showDisplayCard = Config::ShowDisplayCardInPanel();
    m_showAudioMixerInPanel = Config::ShowAudioMixerInPanel();
    m_autoSpeakerAecEnabled = Config::AutoSpeakerAecEnabled();
    m_audioExpandedColumn = Config::GetAudioExpandedColumn();
    m_audioViewMode = static_cast<TrayProtocol::AudioRouterViewMode>(Config::GetAudioRouterViewMode());
    m_audioRouterExpanded = Config::GetAudioRouterExpanded();
    m_audioMicExpanded = Config::GetAudioMicExpanded();
    m_audioFocusedOutputId = Config::GetAudioFocusedOutputId();
    // 异机分屏自动软断开拓扑改为默认静默开启，不因历史注册表值关闭
    m_offHostAutoDisconnectEnabled = true;
    m_audioRoutingMode = Config::GetAudioVolumeRoutingMode();
    m_localSeamWarpEnabled = Config::LocalSeamWarpEnabled();
    m_kvmEngineV3Enabled = MiDisplay::Synergy::LoadPersistedKvmEngineV3Enabled(true);
    m_manualDiagonalInchesByKey = Config::LoadManualDiagonalInchesMap();
    m_forceAlphaOverlayKeys = Config::LoadForceAlphaOverlaySet();
    m_trustedPeerSlots = Config::LoadTrustedPeerSlots();
    m_calibrationOverlay = std::make_unique<Calibration::ScreenCalibrationOverlay>();
    m_displays = EnumerateSortedDisplays();
    for (auto const& disp : m_displays)
    {
        if (!disp.stableKey.empty())
        {
            m_cachedDisplayMetaByKey[disp.stableKey] = disp;
        }
    }
    if (!m_displays.empty())
    {
        (void)DisplayConvergence::EvaluateOsDisplayChange(
            m_displayWriteGate,
            BuildObservedActiveRotations(),
            /*suppressionWindowActive=*/true);
    }
    RefreshDdcDisplayKeyMap();
    RefreshInactiveAvailableDisplays();
    ReloadProfiles();
    UpdateLocalSeamWarpTopology();
    SyncLocalSeamWarpMouseHook();
    RefreshVolumeHookCache();
    UpdateRuntimeDiagnosticSummary();
}

AppState::~AppState()
{
    PrepareForShutdown();
    StopLocalSeamWarpMouseHook();
    StopAudioOutputNotificationWatcher();
    for (auto const& entry : m_monitors)
    {
        if (entry->adbVolumeQueue)
        {
            entry->adbVolumeQueue->Cancel();
        }
    }
    if (m_bleManager)
    {
        m_bleManager->StopAll();
    }
    if (m_ddcManager)
    {
        m_ddcManager->Shutdown();
    }
    m_calibrationActive = false;
    m_calibrationActiveAtomic.store(false, std::memory_order_release);
    if (m_clipSync)
    {
        m_clipSync->Stop();
    }
    if (m_peerLink)
    {
        m_peerLink->AttachSynergyBridge(nullptr);
    }
    if (m_softKvm)
    {
        m_softKvm->SetRustDdcExecuteCallback({});
        m_softKvm->Stop();
    }
    SoftKvm::Engine::EmergencyUnlockCursorAtomic();
    if (m_peerLink)
    {
        m_peerLink->Stop();
    }
    if (m_audioEngine)
    {
        m_audioEngine->Stop();
    }
    // 严格先停 SoftKvm 与 PeerLink，再销毁校准浮层线程，避免停机窗口期内在途回调重入浮层
    if (m_calibrationOverlay)
    {
        m_calibrationOverlay->Stop();
    }
}

TrayProtocol::DisplayBackend AppState::ToProtocolBackend(SystemDisplay::DisplayBackendKind kind) noexcept
{
    switch (kind)
    {
    case SystemDisplay::DisplayBackendKind::Ddc:
        return TrayProtocol::DisplayBackend::Ddc;
    case SystemDisplay::DisplayBackendKind::SoftwareGamma:
        return TrayProtocol::DisplayBackend::SoftwareGamma;
    case SystemDisplay::DisplayBackendKind::Smart:
    case SystemDisplay::DisplayBackendKind::None:
    default:
        return TrayProtocol::DisplayBackend::Smart;
    }
}

TrayProtocol::DisplayControlTier AppState::ToProtocolTier(SystemDisplay::DisplayControlTier tier) noexcept
{
    switch (tier)
    {
    case SystemDisplay::DisplayControlTier::Tier0BuiltinWmi: return TrayProtocol::DisplayControlTier::Tier0BuiltinWmi;
    case SystemDisplay::DisplayControlTier::Tier1Smart: return TrayProtocol::DisplayControlTier::Tier1Smart;
    case SystemDisplay::DisplayControlTier::Tier2Ddc: return TrayProtocol::DisplayControlTier::Tier2Ddc;
    case SystemDisplay::DisplayControlTier::Tier3SoftwareGamma: return TrayProtocol::DisplayControlTier::Tier3SoftwareGamma;
    case SystemDisplay::DisplayControlTier::Tier4AlphaOverlay: return TrayProtocol::DisplayControlTier::Tier4AlphaOverlay;
    default: return TrayProtocol::DisplayControlTier::Tier3SoftwareGamma;
    }
}

TrayProtocol::AudioOutputKind AppState::ToProtocolAudioKind(AudioOutputCategory cat) noexcept
{
    switch (cat)
    {
    case AudioOutputCategory::Hdmi: return TrayProtocol::AudioOutputKind::Hdmi;
    case AudioOutputCategory::DisplayPort: return TrayProtocol::AudioOutputKind::DisplayPort;
    case AudioOutputCategory::Thunderbolt: return TrayProtocol::AudioOutputKind::Thunderbolt;
    case AudioOutputCategory::Bluetooth: return TrayProtocol::AudioOutputKind::Bluetooth;
    case AudioOutputCategory::Usb: return TrayProtocol::AudioOutputKind::Usb;
    case AudioOutputCategory::BuiltIn: return TrayProtocol::AudioOutputKind::BuiltIn;
    case AudioOutputCategory::Headphones: return TrayProtocol::AudioOutputKind::Headphones;
    case AudioOutputCategory::Virtual: return TrayProtocol::AudioOutputKind::Virtual;
    case AudioOutputCategory::Unknown:
    default: return TrayProtocol::AudioOutputKind::Unknown;
    }
}

std::pair<double, double> AppState::EffectiveDisplaySizeMm(SystemDisplay::DisplayInfo const& display) const noexcept
{
    auto it = m_manualDiagonalInchesByKey.find(display.stableKey);
    if (it != m_manualDiagonalInchesByKey.end() && std::isfinite(it->second) && it->second >= 5.0 && it->second <= 200.0)
    {
        double wPx = (display.pixelWidth > 0) ? static_cast<double>(display.pixelWidth)
            : static_cast<double>(std::max(1, display.bounds.Width()));
        double hPx = (display.pixelHeight > 0) ? static_cast<double>(display.pixelHeight)
            : static_cast<double>(std::max(1, display.bounds.Height()));
        if (display.IsPortrait() && wPx > hPx) std::swap(wPx, hPx);
        if (!display.IsPortrait() && hPx > wPx) std::swap(wPx, hPx);
        double const ratio = (hPx > 0.0) ? (wPx / hPx) : (16.0 / 9.0);
        double const diagMm = it->second * 25.4;
        double const hMm = diagMm / std::hypot(ratio, 1.0);
        double const wMm = hMm * ratio;
        if (std::isfinite(wMm) && std::isfinite(hMm) && wMm > 10.0 && hMm > 10.0)
        {
            return { wMm, hMm };
        }
    }
    return display.EffectiveOrientedSizeMm();
}

void AppState::RecomputeEntryControlTier(MonitorEntry& entry, SystemDisplay::DisplayInfo const* display)
{
    auto const prevTier = entry.controlTier;
    if (!entry.isSyntheticExternal)
    {
        entry.controlTier = SystemDisplay::DisplayControlTier::Tier1Smart;
        entry.backendKind = SystemDisplay::DisplayBackendKind::Smart;
        entry.hdrActive = !entry.gdiDeviceName.empty()
            && SystemDisplay::IsDisplayAdvancedColorEnabled(entry.gdiDeviceName);
        return;
    }

    SystemDisplay::DisplayInfo const* disp = display ? display : FindCachedDisplay(entry.physicalDisplayKey);
    entry.hdrActive = !entry.gdiDeviceName.empty()
        && SystemDisplay::IsDisplayAdvancedColorEnabled(entry.gdiDeviceName);
    entry.gammaRampFailed = !entry.gdiDeviceName.empty()
        && SystemDisplay::GammaBlanker::Instance().LastWriteFailed(entry.gdiDeviceName);
    entry.isDisplayLinkOrVirtual =
        AlphaDimmingOverlay::AlphaDimmingPolicy::IsDisplayLinkOrVirtualAdapter(entry.systemName)
        || AlphaDimmingOverlay::AlphaDimmingPolicy::IsDisplayLinkOrVirtualAdapter(entry.physicalDisplayKey);
    entry.forceAlphaOverlay = m_forceAlphaOverlayKeys.contains(entry.physicalDisplayKey);
    auto diagIt = m_manualDiagonalInchesByKey.find(entry.physicalDisplayKey);
    entry.manualDiagonalInches = (diagIt != m_manualDiagonalInchesByKey.end()) ? diagIt->second : 0.0;

    SystemDisplay::DisplayControlCapabilities caps{};
    caps.wmiBrightnessAvailable = m_builtinBrightnessSupported;
    caps.ddcSupported = entry.ddcHardwareSupported;
    caps.forceSoftwareDimming = entry.extPref.forceSoftwareGamma;
    caps.advancedColorEnabled = entry.hdrActive;
    caps.gammaRampFailed = entry.gammaRampFailed;
    caps.isDisplayLinkOrVirtual = entry.isDisplayLinkOrVirtual;
    caps.forceAlphaOverlay = entry.forceAlphaOverlay;

    if (disp != nullptr)
    {
        if (entry.isSyntheticExternal)
        {
            auto evalDisp = *disp;
            evalDisp.isSmartMonitor = false;
            entry.controlTier = SystemDisplay::ClassifyDisplayControlTier(evalDisp, caps);
        }
        else
        {
            entry.controlTier = SystemDisplay::ClassifyDisplayControlTier(*disp, caps);
        }
    }
    else
    {
        SystemDisplay::DisplayInfo synth{};
        synth.stableKey = entry.physicalDisplayKey;
        synth.gdiDeviceName = entry.gdiDeviceName;
        synth.isBuiltin = false;
        synth.isSmartMonitor = false;
        entry.controlTier = SystemDisplay::ClassifyDisplayControlTier(synth, caps);
    }
    entry.backendKind = SystemDisplay::ToLegacyDisplayBackend(entry.controlTier);

    if (!entry.gdiDeviceName.empty() && !entry.isScreenOff)
    {
        if (prevTier == SystemDisplay::DisplayControlTier::Tier4AlphaOverlay
            && entry.controlTier != SystemDisplay::DisplayControlTier::Tier4AlphaOverlay)
        {
            AlphaDimmingOverlay::OverlayManager::Instance().Restore(entry.gdiDeviceName);
        }
        else if (prevTier != SystemDisplay::DisplayControlTier::Tier4AlphaOverlay
            && entry.controlTier == SystemDisplay::DisplayControlTier::Tier4AlphaOverlay)
        {
            SystemDisplay::GammaBlanker::Instance().Restore(entry.gdiDeviceName);
        }
    }
}

bool AppState::IsEntryOnline(MonitorEntry const& entry) noexcept
{
    if (entry.isSyntheticExternal)
    {
        return entry.hasPhysicalDisplay;
    }
    return entry.selection.IsOnline();
}

bool AppState::IsEntryConfigured(MonitorEntry const& entry) noexcept
{
    if (entry.isSyntheticExternal)
    {
        return entry.hasPhysicalDisplay;
    }
    return entry.profile.HasAnyTransport();
}

bool AppState::CanEntryControlVolume(MonitorEntry const& entry) noexcept
{
    if (entry.backendKind == SystemDisplay::DisplayBackendKind::Smart)
    {
        return entry.selection.IsOnline() && entry.lastKnownVolume >= 0;
    }
    if (entry.backendKind == SystemDisplay::DisplayBackendKind::Ddc)
    {
        return entry.hasPhysicalDisplay && entry.ddcVolume.supported;
    }
    return false;
}

bool AppState::CanEntryCaptureVolumeKeys(MonitorEntry const& entry) noexcept
{
    if (!CanEntryControlVolume(entry)) return false;
    if (entry.backendKind == SystemDisplay::DisplayBackendKind::Ddc)
    {
        return entry.extPref.captureVolumeKeys;
    }
    return entry.backendKind == SystemDisplay::DisplayBackendKind::Smart;
}

AppState::MonitorEntry* AppState::ActiveEntry()
{
    if (m_monitors.empty()) return nullptr;
    int idx = std::clamp(m_selectedIndex, 0, static_cast<int>(m_monitors.size()) - 1);
    return m_monitors[static_cast<size_t>(idx)].get();
}

AppState::MonitorEntry const* AppState::ActiveEntry() const
{
    if (m_monitors.empty()) return nullptr;
    int idx = std::clamp(m_selectedIndex, 0, static_cast<int>(m_monitors.size()) - 1);
    return m_monitors[static_cast<size_t>(idx)].get();
}

AppState::MonitorEntry* AppState::FindEntry(std::string const& monitorId)
{
    for (auto const& item : m_monitors)
    {
        if (item->profile.id == monitorId)
        {
            return item.get();
        }
    }
    return nullptr;
}

bool AppState::Online() const
{
    auto const* entry = ActiveEntry();
    return entry && IsEntryOnline(*entry);
}

bool AppState::IsMonitorOnline(std::string const& monitorId) const
{
    for (auto const& item : m_monitors)
    {
        if (item->profile.id == monitorId)
        {
            return IsEntryOnline(*item);
        }
    }
    return false;
}

bool AppState::AdbMissing() const
{
    auto const* entry = ActiveEntry();
    if (!entry || entry->isSyntheticExternal) return false;
    return !entry->profile.HasValidBle() && entry->profile.HasValidAdb() && entry->adbMissing;
}

bool AppState::Configured() const
{
    auto const* entry = ActiveEntry();
    return entry && IsEntryConfigured(*entry);
}

std::optional<int> AppState::CurrentSource() const
{
    auto const* entry = ActiveEntry();
    return entry ? entry->currentSource : std::nullopt;
}

double AppState::Volume() const
{
    auto const* entry = ActiveEntry();
    return entry ? entry->volume : 0.0;
}

double AppState::VolumeMax() const
{
    auto const* entry = ActiveEntry();
    return entry ? entry->volumeMax : 100.0;
}

double AppState::Backlight() const
{
    auto const* entry = ActiveEntry();
    return entry ? entry->backlight : 0.0;
}

bool AppState::Muted() const
{
    auto const* entry = ActiveEntry();
    return entry && entry->muted;
}

bool AppState::CanCaptureVolumeKeys() const
{
    auto const* entry = ActiveEntry();
    return entry && CanEntryCaptureVolumeKeys(*entry);
}

std::wstring AppState::CurrentSourceName() const
{
    return SourceName(CurrentSource().value_or(-1));
}

std::wstring AppState::TrayTooltip() const
{
    if (m_clipSync)
    {
        auto transfers = m_clipSync->GetTransferSnapshots();
        int runningCount = 0;
        int pausedCount = 0;
        uint64_t runningBytesDone = 0;
        uint64_t runningTotalBytes = 0;
        int runningPercentSum = 0;
        int runningKnownCount = 0;
        for (auto const& t : transfers)
        {
            if (t.phase == ClipboardSync::TransferPhase::Running)
            {
                ++runningCount;
                if (t.manifestFinal)
                {
                    ++runningKnownCount;
                    runningPercentSum += std::clamp(t.percent, 0, 100);
                    if (t.totalBytes > 0)
                    {
                        runningBytesDone += std::min(t.bytesDone, t.totalBytes);
                        runningTotalBytes += t.totalBytes;
                    }
                }
            }
            else if (t.phase == ClipboardSync::TransferPhase::Paused)
            {
                ++pausedCount;
            }
        }
        if (runningCount > 0 && pausedCount > 0)
        {
            return L"MiDisplay · " + std::to_wstring(runningCount) + L" 项传输中，"
                + std::to_wstring(pausedCount) + L" 项已暂停";
        }
        if (runningCount > 0)
        {
            if (runningTotalBytes > 0)
            {
                int aggPct = std::clamp(static_cast<int>((runningBytesDone * 100ULL) / runningTotalBytes), 0, 100);
                return L"MiDisplay · 正在传输 " + std::to_wstring(runningCount) + L" 项 · " + std::to_wstring(aggPct) + L"%";
            }
            if (runningKnownCount > 0)
            {
                int aggPct = std::clamp(runningPercentSum / runningKnownCount, 0, 100);
                return L"MiDisplay · 正在传输 " + std::to_wstring(runningCount) + L" 项 · " + std::to_wstring(aggPct) + L"%";
            }
            return L"MiDisplay · 正在传输 " + std::to_wstring(runningCount) + L" 项 · 计算中…";
        }
        if (pausedCount > 0)
        {
            return L"MiDisplay · 已暂停 " + std::to_wstring(pausedCount) + L" 项传输（点击面板继续）";
        }
    }
    if (KvmCursorLockedOnPeer())
    {
        return L"MiDisplay · 共享光标已锁定";
    }
    if (KvmCrossingActive())
    {
        return L"MiDisplay · 跨屏已激活";
    }
    auto const* entry = ActiveEntry();
    if (!entry || !IsEntryConfigured(*entry))
    {
        return L"MiDisplay · 未配置连接通道";
    }
    if (AdbMissing())
    {
        return L"MiDisplay · 未找到 adb，请安装 platform-tools";
    }
    std::wstring prefix = L"MiDisplay";
    if (m_monitors.size() >= 2)
    {
        prefix += L" · " + EntryName(*entry);
    }
    return prefix + L" · " + FormatStatusSummary(*entry);
}

std::wstring AppState::FormatStatusSummary(MonitorEntry const& entry)
{
    if (entry.backendKind == SystemDisplay::DisplayBackendKind::Ddc)
    {
        if (!entry.hasPhysicalDisplay) return L"外接屏已断开";
        if (entry.ddcBrightness.writeOnlyBlindFallback)
        {
            return L"DDC/CI 硬件控制 · 盲写兼容";
        }
        return L"DDC/CI 硬件控制";
    }
    if (entry.backendKind == SystemDisplay::DisplayBackendKind::SoftwareGamma)
    {
        if (!entry.hasPhysicalDisplay) return L"外接屏已断开";
        return L"软件调光模式";
    }

    if (auto primary = entry.selection.primary)
    {
        auto latencyFor = [&entry](BleProtocol::TransportKind kind) -> std::optional<int> {
            return kind == BleProtocol::TransportKind::Bluetooth
                ? entry.bleHealth.latencyMs
                : entry.adbHealth.latencyMs;
        };

        std::wstring summary = TransportDisplayName(*primary);
        if (auto ms = latencyFor(*primary))
        {
            summary += L" " + std::to_wstring(*ms) + L"ms";
        }

        if (auto standby = entry.selection.standbyOnline)
        {
            summary += L" · ";
            summary += TransportDisplayName(*standby);
            if (auto ms = latencyFor(*standby))
            {
                summary += L" " + std::to_wstring(*ms) + L"ms";
            }
            summary += L" 热备";
        }
        else if (auto backup = entry.selection.configuredBackup)
        {
            summary += L" · ";
            summary += TransportDisplayName(*backup);
            summary += L" 备用离线";
        }

        summary += L" · 当前: ";
        summary += SourceName(entry.currentSource.value_or(-1));
        return summary;
    }

    if (!entry.profile.HasAnyTransport())
    {
        if (entry.profile.bleEnabled && !BleProtocol::IsValidToken(entry.profile.bleToken))
        {
            return L"蓝牙 Token 格式无效，请在设置中检查";
        }
        return L"未启用连接通道";
    }

    std::vector<std::wstring> parts;
    if (entry.profile.HasValidBle())
    {
        parts.push_back(!entry.bleError.empty() ? entry.bleError : std::wstring(BleStatusLabel(entry.bleStatus)));
    }
    if (entry.profile.HasValidAdb())
    {
        if (entry.adbMissing)
        {
            parts.push_back(L"未找到 adb，请安装 platform-tools");
        }
        else if (!entry.adbError.empty())
        {
            parts.push_back(entry.adbError);
        }
        else
        {
            auto addr = entry.profile.NormalizedAdbAddress().value_or(entry.profile.adbAddress);
            parts.push_back(L"未连接 " + addr);
        }
    }

    std::wstring joined;
    for (size_t i = 0; i < parts.size(); ++i)
    {
        if (i > 0) joined += L" · ";
        joined += parts[i];
    }
    return joined.empty() ? std::wstring(L"未连接") : joined;
}

TrayProtocol::Snapshot AppState::Snapshot() const
{
    TrayProtocol::Snapshot snap{};
    int count = std::min(static_cast<int>(m_monitors.size()), TrayProtocol::MaxMonitors);
    snap.monitorCount = count;
    snap.selectedMonitor = count > 0 ? std::clamp(m_selectedIndex, 0, count - 1) : 0;
    snap.syncInputSwitch = m_syncInputSwitch;
    snap.showPictureControls = m_showPictureControls;
    snap.showDisplayCard = m_showDisplayCard;

    auto const identities = BuildIdentityEntries();
    snap.canSwapDisplayBindings = !m_handoff &&
        SystemDisplay::DisplayIdentityMapper::CanSwapBindings(m_displays, identities);
    int const slotCount = (std::min)(static_cast<int>(m_displays.size()), TrayProtocol::MaxMonitors);
    int nextSlot = slotCount;
    for (int i = 0; i < slotCount; ++i)
    {
        auto const& display = m_displays[static_cast<size_t>(i)];
        auto& slot = snap.physicalDisplays[i];
        CopyWideTruncated(slot.title, std::size(slot.title),
            SystemDisplay::DisplayIdentityMapper::ResolvedDisplayTitle(display, identities, m_displayMapping));
        std::wstring subtitle = display.Subtitle();
        if (!display.spatialTag.empty())
        {
            subtitle = subtitle.empty() ? display.spatialTag : display.spatialTag + L" · " + subtitle;
        }
        CopyWideTruncated(slot.subtitle, std::size(slot.subtitle), subtitle);
        CopyWideTruncated(slot.stableKey, std::size(slot.stableKey), display.stableKey);
        auto bound = m_displayMapping.monitorIdByDisplayKey.find(display.stableKey);
        if (bound != m_displayMapping.monitorIdByDisplayKey.end())
        {
            for (auto const& monitor : m_monitors)
            {
                if (monitor->profile.id == bound->second)
                {
                    CopyWideTruncated(slot.boundMonitorName, std::size(slot.boundMonitorName), EntryName(*monitor));
                    break;
                }
            }
        }
        slot.bounds = ToRect(display.bounds);
        slot.isBuiltin = display.isBuiltin;
        slot.isPrimary = display.isPrimary;
        slot.isPortrait = display.IsPortrait();
        slot.isSmartMonitor = display.isSmartMonitor;
        auto [owMm, ohMm] = EffectiveDisplaySizeMm(display);
        slot.orientedWidthMm = owMm;
        slot.orientedHeightMm = ohMm;
        slot.refreshRateHz = display.refreshRateHz > 0 ? display.refreshRateHz : 0;
        if (auto diagIt = m_manualDiagonalInchesByKey.find(display.stableKey);
            diagIt != m_manualDiagonalInchesByKey.end())
        {
            slot.manualDiagonalInches = diagIt->second;
        }
        slot.forceAlphaOverlay = m_forceAlphaOverlayKeys.contains(display.stableKey);
        slot.isHdrActive = !display.gdiDeviceName.empty()
            && SystemDisplay::IsDisplayAdvancedColorEnabled(display.gdiDeviceName);
        slot.isSoftDisconnected = SystemDisplay::CcdSoftDisconnectManager::Instance().IsSoftDisconnected(display.stableKey);
        if (display.isBuiltin)
        {
            SystemDisplay::DisplayControlCapabilities bcaps{};
            bcaps.wmiBrightnessAvailable = m_builtinBrightnessSupported;
            bcaps.advancedColorEnabled = slot.isHdrActive;
            bcaps.forceAlphaOverlay = slot.forceAlphaOverlay;
            slot.controlTier = ToProtocolTier(SystemDisplay::ClassifyDisplayControlTier(display, bcaps));
            slot.backend = TrayProtocol::DisplayBackend::SoftwareGamma;
        }
        else if (display.IsConfigurableSmartMonitor())
        {
            slot.backend = TrayProtocol::DisplayBackend::Smart;
            slot.controlTier = TrayProtocol::DisplayControlTier::Tier1Smart;
            if (!m_displayMapping.monitorIdByDisplayKey.contains(display.stableKey))
            {
                for (auto const& mon : m_monitors)
                {
                    if (mon->isSyntheticExternal && mon->physicalDisplayKey == display.stableKey)
                    {
                        slot.backend = ToProtocolBackend(mon->backendKind);
                        slot.controlTier = ToProtocolTier(mon->controlTier);
                        slot.ddcProbed = mon->ddcProbed;
                        slot.ddcHardwareSupported = mon->ddcHardwareSupported;
                        slot.ddcVolumeSupported = mon->ddcVolume.supported;
                        slot.ddcContrastSupported = mon->ddcContrast.supported;
                        slot.ddcContrast = mon->ddcContrast.cachedPercent;
                        slot.isHdrActive = mon->hdrActive;
                        slot.forceAlphaOverlay = mon->forceAlphaOverlay;
                        slot.anchoredLocalInputCode = mon->extPref.anchoredLocalInputCode.value_or(0);
                        CopyWideTruncated(slot.boundMonitorName, std::size(slot.boundMonitorName), EntryName(*mon));
                        break;
                    }
                }
            }
        }
        else if (display.IsExternalDisplay())
        {
            slot.backend = TrayProtocol::DisplayBackend::SoftwareGamma;
            slot.controlTier = TrayProtocol::DisplayControlTier::Tier3SoftwareGamma;
            for (auto const& mon : m_monitors)
            {
                if (mon->isSyntheticExternal && mon->physicalDisplayKey == display.stableKey)
                {
                    slot.backend = ToProtocolBackend(mon->backendKind);
                    slot.controlTier = ToProtocolTier(mon->controlTier);
                    slot.ddcProbed = mon->ddcProbed;
                    slot.ddcHardwareSupported = mon->ddcHardwareSupported;
                    slot.ddcVolumeSupported = mon->ddcVolume.supported;
                    slot.ddcContrastSupported = mon->ddcContrast.supported;
                    slot.ddcContrast = mon->ddcContrast.cachedPercent;
                    slot.isHdrActive = mon->hdrActive;
                    slot.forceAlphaOverlay = mon->forceAlphaOverlay;
                    slot.anchoredLocalInputCode = mon->extPref.anchoredLocalInputCode.value_or(0);
                    CopyWideTruncated(slot.boundMonitorName, std::size(slot.boundMonitorName), EntryName(*mon));
                    break;
                }
            }
        }
    }

    // 保留本机已软断开的物理显示器（含未配对普通屏/智能屏），支持在屏幕管理中单独一键恢复
    {
        auto isAlreadyInPhysicalSlots = [&](std::wstring const& candidateKey) -> bool {
            for (int k = 0; k < nextSlot; ++k)
            {
                if (OffHostDisconnect::Detail::DisplayKeysEqual(snap.physicalDisplays[k].stableKey, candidateKey))
                {
                    return true;
                }
            }
            return false;
        };

        auto findCachedMeta = [&](std::wstring const& key) -> SystemDisplay::DisplayInfo const* {
            if (auto it = m_cachedDisplayMetaByKey.find(key); it != m_cachedDisplayMetaByKey.end())
            {
                return &it->second;
            }
            for (auto const& [k, v] : m_cachedDisplayMetaByKey)
            {
                if (OffHostDisconnect::Detail::DisplayKeysEqual(k, key))
                {
                    return &v;
                }
            }
            return nullptr;
        };

        auto appendSoftDisconnectedSlot = [&](
            std::wstring const& key,
            std::wstring const& fallbackName,
            SystemDisplay::InactiveAvailableDisplay const* inactive)
        {
            if (key.empty() || nextSlot >= TrayProtocol::MaxMonitors || isAlreadyInPhysicalSlots(key))
            {
                return;
            }
            auto& slot = snap.physicalDisplays[nextSlot++];
            auto const* cached = findCachedMeta(key);

            std::wstring title = fallbackName;
            if (title.empty())
            {
                if (auto it = m_manualSoftDisconnectedNames.find(key);
                    it != m_manualSoftDisconnectedNames.end() && !it->second.empty())
                {
                    title = it->second;
                }
                else if (cached != nullptr)
                {
                    title = !cached->friendlyName.empty() ? cached->friendlyName : cached->gdiDeviceName;
                }
                else if (inactive != nullptr && !inactive->friendlyName.empty())
                {
                    title = inactive->friendlyName;
                }
            }
            if (title.empty())
            {
                title = L"外接显示器";
            }

            CopyWideTruncated(slot.title, std::size(slot.title), title);
            CopyWideTruncated(slot.subtitle, std::size(slot.subtitle),
                (cached != nullptr && !cached->Subtitle().empty()) ? cached->Subtitle() : std::wstring(L"已软断开"));
            CopyWideTruncated(slot.stableKey, std::size(slot.stableKey), key);
            slot.isBuiltin = (cached != nullptr) ? cached->isBuiltin : (inactive != nullptr ? inactive->isBuiltin : false);
            slot.isPrimary = false;
            slot.isPortrait = (cached != nullptr) ? cached->IsPortrait() : false;
            slot.isSmartMonitor = (cached != nullptr)
                ? cached->isSmartMonitor
                : (inactive != nullptr
                    ? inactive->isSmartMonitor
                    : SystemDisplay::SmartMonitorCatalog::IsSupportedSmartMonitor(key));
            if (cached != nullptr)
            {
                slot.bounds = ToRect(cached->bounds);
                auto [owMm, ohMm] = EffectiveDisplaySizeMm(*cached);
                slot.orientedWidthMm = owMm;
                slot.orientedHeightMm = ohMm;
                slot.refreshRateHz = cached->refreshRateHz > 0 ? cached->refreshRateHz : 0;
            }
            else if (inactive != nullptr && inactive->widthMm > 0.0 && inactive->heightMm > 0.0)
            {
                slot.orientedWidthMm = inactive->widthMm;
                slot.orientedHeightMm = inactive->heightMm;
            }
            if (auto diagIt = m_manualDiagonalInchesByKey.find(key);
                diagIt != m_manualDiagonalInchesByKey.end())
            {
                slot.manualDiagonalInches = diagIt->second;
            }
            slot.forceAlphaOverlay = m_forceAlphaOverlayKeys.contains(key);
            slot.isSoftDisconnected = true;
            slot.backend = slot.isSmartMonitor
                ? TrayProtocol::DisplayBackend::Smart
                : TrayProtocol::DisplayBackend::SoftwareGamma;
            slot.controlTier = slot.isSmartMonitor
                ? TrayProtocol::DisplayControlTier::Tier1Smart
                : TrayProtocol::DisplayControlTier::Tier3SoftwareGamma;
        };

        for (auto const& key : m_manualSoftDisconnectedKeys)
        {
            SystemDisplay::InactiveAvailableDisplay const* matchedInactive = nullptr;
            for (auto const& inact : m_inactiveAvailableDisplays)
            {
                if (OffHostDisconnect::Detail::DisplayKeysEqual(inact.stableKey, key))
                {
                    matchedInactive = &inact;
                    break;
                }
            }
            std::wstring name;
            if (auto it = m_manualSoftDisconnectedNames.find(key); it != m_manualSoftDisconnectedNames.end())
            {
                name = it->second;
            }
            appendSoftDisconnectedSlot(key, name, matchedInactive);
        }

        for (auto const& inact : m_inactiveAvailableDisplays)
        {
            if (!ShouldRetainInactiveDisplay(inact))
            {
                continue;
            }
            appendSoftDisconnectedSlot(inact.stableKey, inact.friendlyName, &inact);
        }
    }
    snap.physicalDisplayCount = nextSlot;

    snap.hudMode = m_hud.mode;
    snap.hudValue = m_hud.value;
    snap.hudMax = m_hud.max;
    snap.hudMuted = m_hud.muted;
    snap.hudRemainingSec = m_hud.remainingSec;
    snap.hudProgressPermille = m_hud.progressPermille;
    snap.hudScreenIndex = m_hud.screenIndex;
    snap.hudIsPortrait = m_hud.isPortrait;
    snap.hudHasTargetRect = m_hud.hasTargetRect;
    snap.hudTargetRect = m_hud.targetRect;
    CopyWideTruncated(snap.hudHeadline, std::size(snap.hudHeadline), m_hud.headline);
    CopyWideTruncated(snap.hudSubtitle, std::size(snap.hudSubtitle), m_hud.subtitle);
    CopyWideTruncated(snap.hudBadge, std::size(snap.hudBadge), m_hud.badge);

    for (int i = 0; i < count; ++i)
    {
        auto const& mon = m_monitors[static_cast<size_t>(i)];
        CopyAsciiTruncated(
            snap.monitors[i].id,
            std::size(snap.monitors[i].id),
            mon->profile.id);
        CopyWideTruncated(
            snap.monitors[i].name,
            std::size(snap.monitors[i].name),
            EntryName(*mon));
        snap.monitors[i].online = IsEntryOnline(*mon);
#ifdef MIDISPLAY_GPUI_G3
        snap.monitors[i].liveLight = static_cast<int>(std::lround(mon->backlight));
        snap.monitors[i].liveInput = mon->currentSource.value_or(-1);
#endif
        snap.monitors[i].bleOnline = mon->bleHealth.online;
        snap.monitors[i].adbOnline = mon->adbHealth.online;
        snap.monitors[i].supportedInputsMask = mon->supportedInputsMask;
        snap.monitors[i].isAutoSoftDisconnected = mon->isAutoSoftDisconnected;
        snap.monitors[i].backend = ToProtocolBackend(mon->backendKind);
        snap.monitors[i].controlTier = ToProtocolTier(mon->controlTier);
        snap.monitors[i].isBuiltin = false;
        auto& ccdMgr = SystemDisplay::CcdSoftDisconnectManager::Instance();
        auto const* matchedInact = (!mon->isSyntheticExternal && mon->physicalDisplayKey.empty())
            ? FindMatchedInactiveDisplay(*mon)
            : nullptr;
        bool const retainedInactive = (matchedInact != nullptr && ShouldRetainInactiveDisplay(*matchedInact));
        bool const linkedSoftDisconnected = retainedInactive
            || (!mon->profile.linkedDisplayKey.empty()
                && (m_manualSoftDisconnectedKeys.contains(mon->profile.linkedDisplayKey)
                    || ccdMgr.IsSoftDisconnected(mon->profile.linkedDisplayKey)));
        snap.monitors[i].isManualSoftDisconnected =
            retainedInactive
            || (!mon->physicalDisplayKey.empty() && m_manualSoftDisconnectedKeys.contains(mon->physicalDisplayKey))
            || (!mon->pinnedDisplayKey.empty() && m_manualSoftDisconnectedKeys.contains(mon->pinnedDisplayKey))
            || (!mon->profile.linkedDisplayKey.empty() && m_manualSoftDisconnectedKeys.contains(mon->profile.linkedDisplayKey));
        snap.monitors[i].supportsDdcVolume = (mon->backendKind == SystemDisplay::DisplayBackendKind::Ddc && mon->ddcVolume.supported);
        snap.monitors[i].supportsDdcInput = (mon->backendKind == SystemDisplay::DisplayBackendKind::Ddc && mon->ddcInputSupported);
        snap.monitors[i].supportsDdcContrast = (mon->backendKind == SystemDisplay::DisplayBackendKind::Ddc && mon->ddcContrast.supported);
        snap.monitors[i].forceAlphaOverlay = mon->forceAlphaOverlay;
        snap.monitors[i].captureVolumeKeys = (mon->backendKind == SystemDisplay::DisplayBackendKind::Smart)
            ? true
            : mon->extPref.captureVolumeKeys;
        std::wstring const monEffectiveKey = !mon->physicalDisplayKey.empty()
            ? mon->physicalDisplayKey
            : (!mon->pinnedDisplayKey.empty()
                ? mon->pinnedDisplayKey
                : ((mon->isAutoSoftDisconnected || linkedSoftDisconnected)
                    ? (!mon->profile.linkedDisplayKey.empty()
                        ? mon->profile.linkedDisplayKey
                        : (matchedInact != nullptr ? matchedInact->stableKey : std::wstring{}))
                    : std::wstring{}));
        CopyWideTruncated(snap.monitors[i].stableKey, std::size(snap.monitors[i].stableKey), monEffectiveKey);
    }

    if (auto const* entry = ActiveEntry())
    {
        snap.source = entry->currentSource.value_or(-1);
        snap.volume = static_cast<int>(std::lround(entry->volume));
        snap.maximum = (std::max)(1, static_cast<int>(std::lround(entry->volumeMax)));
        snap.backlight = static_cast<int>(std::lround(entry->backlight));
        snap.online = IsEntryOnline(*entry);
        snap.adbMissing = AdbMissing();
        snap.configured = IsEntryConfigured(*entry);
        snap.muted = entry->muted;
        snap.isScreenOff = entry->isScreenOff;
        snap.selectedIsPortrait = entry->isPortrait;
        snap.supportedInputsMask = entry->supportedInputsMask;
        snap.selectedBackend = ToProtocolBackend(entry->backendKind);
        snap.selectedTier = ToProtocolTier(entry->controlTier);
        snap.selectedSupportsVolume = CanEntryControlVolume(*entry);
        snap.selectedSupportsInput = (entry->backendKind == SystemDisplay::DisplayBackendKind::Smart)
            || (entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc && entry->ddcInputSupported);
        snap.selectedDdcBlindWrite = (entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc
            && entry->ddcBrightness.writeOnlyBlindFallback);
        snap.selectedSupportsContrast = (entry->controlTier == SystemDisplay::DisplayControlTier::Tier2Ddc
            && entry->ddcContrast.supported);
        snap.selectedContrast = entry->ddcContrast.cachedPercent;
        snap.selectedForceAlphaOverlay = entry->forceAlphaOverlay;
        snap.selectedAlphaOverlayActive = (!entry->gdiDeviceName.empty()
            && AlphaDimmingOverlay::OverlayManager::Instance().IsActive(entry->gdiDeviceName));
        snap.selectedHdrActive = entry->hdrActive;
        auto& ccdSel = SystemDisplay::CcdSoftDisconnectManager::Instance();
        auto const* selMatchedInact = (!entry->isSyntheticExternal && entry->physicalDisplayKey.empty())
            ? FindMatchedInactiveDisplay(*entry)
            : nullptr;
        bool const selRetainedInactive = (selMatchedInact != nullptr && ShouldRetainInactiveDisplay(*selMatchedInact));
        bool const selLinkedSoftDisconnected = selRetainedInactive
            || (!entry->profile.linkedDisplayKey.empty()
                && (m_manualSoftDisconnectedKeys.contains(entry->profile.linkedDisplayKey)
                    || ccdSel.IsSoftDisconnected(entry->profile.linkedDisplayKey)));
        std::wstring const effectiveKey = !entry->physicalDisplayKey.empty()
            ? entry->physicalDisplayKey
            : (!entry->pinnedDisplayKey.empty()
                ? entry->pinnedDisplayKey
                : ((entry->isAutoSoftDisconnected || selLinkedSoftDisconnected)
                    ? (!entry->profile.linkedDisplayKey.empty()
                        ? entry->profile.linkedDisplayKey
                        : (selMatchedInact != nullptr ? selMatchedInact->stableKey : std::wstring{}))
                    : std::wstring{}));
        snap.selectedSoftDisconnected = !effectiveKey.empty()
            && (selRetainedInactive
                || ccdSel.IsSoftDisconnected(effectiveKey)
                || m_manualSoftDisconnectedKeys.contains(effectiveKey));
        snap.selectedCanSoftDisconnect = !effectiveKey.empty()
            && (snap.selectedSoftDisconnected || m_displays.size() >= 2);
        snap.selectedAnchoredInputCode = entry->extPref.anchoredLocalInputCode.value_or(0);

        if (entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc)
        {
            snap.activeChannel = TrayProtocol::TransportChannel::Ddc;
            snap.standbyChannel = TrayProtocol::TransportChannel::None;
            auto peerIt = m_peerLearnedInputByDisplayKey.find(entry->physicalDisplayKey);
            uint16_t peerAnchoredCode = (peerIt != m_peerLearnedInputByDisplayKey.end()) ? peerIt->second : 0;
            snap.selectedHasPeerDdcMatch = (peerAnchoredCode != 0);
            snap.selectedPeerAnchoredInputCode = peerAnchoredCode;

            int ddcCount = std::min(static_cast<int>(entry->ddcResolvedInputs.size()), TrayProtocol::MaxDdcInputs);
            snap.ddcInputCount = ddcCount;
            for (int k = 0; k < ddcCount; ++k)
            {
                auto const& port = entry->ddcResolvedInputs[static_cast<size_t>(k)];
                snap.ddcInputs[k].code = port.code;
                snap.ddcInputs[k].vcpOpcode = port.vcpOpcode;
                snap.ddcInputs[k].isCustom = port.isCustom;
                snap.ddcInputs[k].isLocalAnchored = port.isLocalAnchored;
                snap.ddcInputs[k].isPeerAnchored = (peerAnchoredCode != 0 && port.vcpOpcode == DdcProtocol::kVcpInputSource && port.code == peerAnchoredCode);
                CopyWideTruncated(snap.ddcInputs[k].label, std::size(snap.ddcInputs[k].label), port.label);
            }
        }
        else if (entry->controlTier == SystemDisplay::DisplayControlTier::Tier4AlphaOverlay)
        {
            snap.activeChannel = TrayProtocol::TransportChannel::AlphaOverlay;
            snap.standbyChannel = TrayProtocol::TransportChannel::None;
        }
        else if (entry->backendKind == SystemDisplay::DisplayBackendKind::SoftwareGamma)
        {
            snap.activeChannel = TrayProtocol::TransportChannel::SoftwareGamma;
            snap.standbyChannel = TrayProtocol::TransportChannel::None;
        }
        else
        {
            snap.activeChannel = ToProtocolChannel(entry->selection.primary);
            snap.standbyChannel = ToProtocolChannel(entry->selection.standbyOnline);
        }

        if (entry->selection.primary == BleProtocol::TransportKind::Bluetooth)
        {
            snap.activeLatencyMs = entry->bleHealth.latencyMs.value_or(-1);
            snap.standbyLatencyMs = entry->adbHealth.latencyMs.value_or(-1);
        }
        else if (entry->selection.primary == BleProtocol::TransportKind::Adb)
        {
            snap.activeLatencyMs = entry->adbHealth.latencyMs.value_or(-1);
            snap.standbyLatencyMs = entry->bleHealth.latencyMs.value_or(-1);
        }

        CopyWideTruncated(snap.selectedName, std::size(snap.selectedName), EntryName(*entry));
        CopyWideTruncated(snap.statusSummary, std::size(snap.statusSummary), FormatStatusSummary(*entry));

        snap.pictureMode = entry->pictureMode;
        snap.localDimming = entry->localDimming;
        snap.isHdr = entry->isHdr;
        snap.bleAuthFailed = entry->bleStatus == BleStatus::AuthFailed;
        snap.canRepairBleViaAdb = CanRepairBleViaAdb();
        snap.bleRepairing = entry->bleRepairing;
        CopyWideTruncated(snap.bleRepairMessage, std::size(snap.bleRepairMessage), entry->bleRepairMessage);

        auto mode = entry->pictureMode >= 0 && entry->pictureMode <= 2
            ? static_cast<BleProtocol::PictureMode>(entry->pictureMode)
            : BleProtocol::PictureMode::Unknown;
        std::optional<BleProtocol::LocalDimmingLevel> dimming = BleProtocol::ParseLocalDimming(entry->localDimming);
        CopyWideTruncated(
            snap.pictureSummary,
            std::size(snap.pictureSummary),
            Util::Utf8ToWide(BleProtocol::PictureSummary(mode, entry->isHdr, dimming)));

        for (size_t i = 0; i < kSourceCount && i < std::size(snap.portHostOs); ++i)
        {
            auto it = entry->portHosts.find(kSourceItems[i].id);
            snap.portHostOs[i] = (it != entry->portHosts.end())
                ? static_cast<int>(it->second)
                : static_cast<int>(BleProtocol::ConnectedHostOS::None);
        }
    }
    else
    {
        CopyWideTruncated(snap.selectedName, std::size(snap.selectedName), L"Redmi G Pro 27U");
        CopyWideTruncated(snap.statusSummary, std::size(snap.statusSummary), L"未配置设备地址");
    }

    // —— 填充 Peer Link 双机协同与全局多屏布局 POD 快照 ——
    snap.peerStatus = static_cast<TrayProtocol::PeerLinkStatus>(static_cast<int>(m_peerState.state));
    snap.peerPaired = m_peerState.paired;
    snap.peerControlConnected = m_peerState.controlConnected;
    snap.peerBulkConnected = m_peerState.bulkConnected;
    snap.peerIsLinkLocal = m_peerState.activeIsLinkLocal;
    snap.peerIsWired = m_peerState.activeIsWired;
    snap.peerIsScanning = m_peerState.isScanning;
    snap.peerRttMs = m_peerState.activeRttMs;
    CopyWideTruncated(snap.peerLocalHostName, std::size(snap.peerLocalHostName), Util::Utf8ToWide(m_peerState.localHostName));
    CopyAsciiTruncated(snap.peerLocalHostId, std::size(snap.peerLocalHostId), m_peerState.localHostId);
    CopyWideTruncated(snap.peerHostName, std::size(snap.peerHostName), Util::Utf8ToWide(m_peerState.peerHostName));
    CopyAsciiTruncated(snap.peerHostId, std::size(snap.peerHostId), m_peerState.peerHostId);
    CopyAsciiTruncated(snap.peerOs, std::size(snap.peerOs), m_peerState.peerOs);
    // 展示地址：剥离 ::ffff: 与 %scope，长 IPv6 缩略为 fe80::...xxxx，避免 char[24] 截断与撑破 UI 单行
    CopyAsciiTruncated(
        snap.peerActiveIp, std::size(snap.peerActiveIp),
        LanScanner::FormatCompactDisplayAddress(m_peerState.activePeerIp));
    CopyAsciiTruncated(
        snap.peerLocalIp, std::size(snap.peerLocalIp),
        LanScanner::FormatCompactDisplayAddress(m_peerState.activeLocalIp));
    snap.peerLocalTransport = ToTrayTransport(m_peerState.activeLocalTransport);
    if (m_peerState.controlConnected && m_peerTopology.has_value())
    {
        snap.peerRemoteTransport = ParseTransportTag(m_peerTopology->localTransport);
        snap.peerRemoteIsLinkLocal = m_peerTopology->localLinkLocal;
    }
    CopyWideTruncated(snap.peerErrorMessage, std::size(snap.peerErrorMessage), Util::Utf8ToWide(m_peerState.lastError));

    if (m_peerState.pendingTrust.has_value())
    {
        snap.hasPendingTrust = true;
        CopyAsciiTruncated(snap.pendingTrustHostId, std::size(snap.pendingTrustHostId), m_peerState.pendingTrust->hostId);
        CopyWideTruncated(snap.pendingTrustHostName, std::size(snap.pendingTrustHostName),
            Util::Utf8ToWide(m_peerState.pendingTrust->hostName));
        CopyAsciiTruncated(snap.pendingTrustOs, std::size(snap.pendingTrustOs), m_peerState.pendingTrust->os);
        CopyAsciiTruncated(snap.pendingTrustIp, std::size(snap.pendingTrustIp), m_peerState.pendingTrust->ip);
    }

    int discCount = std::min(static_cast<int>(m_peerState.discoveredHosts.size()), TrayProtocol::MaxPeerDiscoveredHosts);
    snap.peerDiscoveredCount = discCount;
    for (int i = 0; i < discCount; ++i)
    {
        auto const& src = m_peerState.discoveredHosts[static_cast<size_t>(i)];
        auto& dst = snap.peerDiscovered[i];
        CopyAsciiTruncated(dst.hostId, std::size(dst.hostId), src.hostId);
        CopyWideTruncated(dst.hostName, std::size(dst.hostName), Util::Utf8ToWide(src.hostName));
        CopyAsciiTruncated(dst.os, std::size(dst.os), src.os);
        CopyAsciiTruncated(dst.ip, std::size(dst.ip), LanScanner::FormatCompactDisplayAddress(src.bestIp));
        dst.ctrlPort = src.ctrlPort;
        dst.isLinkLocal = src.isLinkLocal;
        dst.isWiredHint = src.isWiredHint;
        dst.rttMs = src.rttMs;
    }

    if (m_peerTopology.has_value())
    {
        int rCount = 0;
        for (auto const& d : m_peerTopology->displays)
        {
            if (rCount >= TrayProtocol::MaxPeerRemoteDisplays) break;
            if (!d.isActive) continue;
            auto& dst = snap.peerRemoteDisplays[rCount++];
            CopyWideTruncated(dst.name, std::size(dst.name), Util::Utf8ToWide(d.name));
            CopyAsciiTruncated(dst.displayKey, std::size(dst.displayKey), d.displayKey);
            CopyAsciiTruncated(dst.pnpId, std::size(dst.pnpId), d.pnpId);
            dst.serialNumber = d.serialNumber;
            dst.orientedWidthMm = d.orientedWidthMm > 0.0 ? d.orientedWidthMm : 597.0;
            dst.orientedHeightMm = d.orientedHeightMm > 0.0 ? d.orientedHeightMm : 336.0;
            dst.pixelWidth = d.pixelWidth;
            dst.pixelHeight = d.pixelHeight;
            dst.isActive = d.isActive;
            dst.supportsDdcInput = d.supportsDdcInput;
            dst.anchoredVcp60 = static_cast<uint16_t>(std::clamp(d.anchoredVcp60, 0, 65535));
        }
        snap.peerRemoteDisplayCount = rCount;
    }

    // 投影 UnifiedWorkspaceLayout 全量多屏（若尚未初始化，现场合成当前本机活跃屏）
    PeerProtocol::UnifiedWorkspaceLayout effectiveUnified = m_peerConfig.unifiedLayout;
    if (effectiveUnified.IsEmpty() && !m_displays.empty())
    {
        auto localTopo = BuildLocalPeerTopology();
        effectiveUnified = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            std::nullopt, localTopo, m_peerTopology, 0, true, &m_peerConfig.rememberedDisplayOrigins, &m_physicalTopology);
    }
    snap.unifiedLayoutUpdatedAtMs = effectiveUnified.updatedAtMs;
    int uCount = std::min(static_cast<int>(effectiveUnified.displays.size()), TrayProtocol::MaxUnifiedDisplays);
    snap.unifiedDisplayCount = uCount;
    for (int i = 0; i < uCount; ++i)
    {
        auto const& src = effectiveUnified.displays[static_cast<size_t>(i)];
        auto& dst = snap.unifiedDisplays[i];
        CopyAsciiTruncated(dst.hostId, std::size(dst.hostId), src.hostId);
        CopyAsciiTruncated(dst.hostOs, std::size(dst.hostOs), PeerProtocol::NormalizeOsTag(src.hostOs));
        CopyWideTruncated(dst.hostName, std::size(dst.hostName), Util::Utf8ToWide(src.hostName));
        CopyAsciiTruncated(dst.displayKey, std::size(dst.displayKey), src.displayKey);
        CopyAsciiTruncated(dst.pnpId, std::size(dst.pnpId), src.pnpId);
        dst.serialNumber = src.serialNumber;
        CopyWideTruncated(dst.title, std::size(dst.title), Util::Utf8ToWide(src.name));
        dst.isBuiltin = src.isBuiltin;
        dst.isPrimary = src.isPrimary;
        dst.isLocal = (src.hostId == m_peerConfig.localHostId);
        dst.rotationDegrees = src.rotationDegrees;
        dst.widthMm = src.widthMm > 10.0 ? src.widthMm : 597.0;
        dst.heightMm = src.heightMm > 10.0 ? src.heightMm : 336.0;
        dst.logicalW = src.logicalW > 1.0 ? src.logicalW : 1920.0;
        dst.logicalH = src.logicalH > 1.0 ? src.logicalH : 1080.0;
        dst.xMm = src.xMm;
        dst.yMm = src.yMm;
    }

    snap.peerLayoutRevision = m_peerConfig.sharedLayout.revision;
    snap.peerLayoutEdge = static_cast<TrayProtocol::PeerLayoutEdge>(
        static_cast<int>(PeerLayout::ParseEdge(m_peerConfig.sharedLayout.adjacency.edgeOnAnchor)));
    snap.peerLayoutOffsetMm = m_peerConfig.sharedLayout.adjacency.offsetMm;
    CopyAsciiTruncated(snap.peerLayoutAnchorHostId, std::size(snap.peerLayoutAnchorHostId),
        m_peerConfig.sharedLayout.adjacency.anchorHostId);
    CopyAsciiTruncated(snap.peerLayoutAnchorDisplayKey, std::size(snap.peerLayoutAnchorDisplayKey),
        m_peerConfig.sharedLayout.adjacency.anchorDisplayKey);
    CopyAsciiTruncated(snap.peerLayoutPeerDisplayKey, std::size(snap.peerLayoutPeerDisplayKey),
        m_peerConfig.sharedLayout.adjacency.peerDisplayKey);

    if (auto pullCandidate = FindRelayPullBackCandidate(-1))
    {
        snap.canRelayPullBackToLocal = true;
        CopyWideTruncated(snap.relayPullBackMonitorName, std::size(snap.relayPullBackMonitorName),
            pullCandidate->monitorName);
    }
    CopyWideTruncated(snap.relayStatusMessage, std::size(snap.relayStatusMessage), m_peerRelayStatus);

    // —— 填充剪贴板与跨机文件粘贴/传输双层进度 POD 快照 ——
    if (m_clipSync)
    {
        auto clip = m_clipSync->GetUiSnapshot();
        snap.clipboardSyncEnabled = clip.enabled;
        snap.remoteFileArmed = clip.pendingRemote.armed;
        snap.remoteFileItemCount = clip.pendingRemote.itemCount;
        snap.remoteFileHasDirs = clip.pendingRemote.hasDirectories;
        snap.remoteFileKnownBytes = clip.pendingRemote.knownBytes;
        CopyWideTruncated(snap.remoteFileName, std::size(snap.remoteFileName), clip.pendingRemote.displayName);

        snap.transferDirection = static_cast<int>(clip.transfer.direction);
        snap.transferPhase = static_cast<int>(clip.transfer.phase);
        snap.transferManifestFinal = clip.transfer.manifestFinal;
        snap.transferFilesDone = clip.transfer.filesDone;
        snap.transferTotalFiles = clip.transfer.totalFiles;
        snap.transferBytesDone = clip.transfer.bytesDone;
        snap.transferTotalBytes = clip.transfer.totalBytes;
        snap.transferPercent = clip.transfer.percent;
        snap.transferBytesPerSec = clip.transfer.ewmaBytesPerSec;
        snap.transferEtaSeconds = clip.transfer.etaSeconds;
        snap.transferCapsuleVisible = clip.transfer.capsuleVisible;
        CopyWideTruncated(snap.transferHeadline, std::size(snap.transferHeadline), Util::Utf8ToWide(clip.transfer.headline));
        if (clip.transferFallbackDefaultNotice)
        {
            CopyWideTruncated(snap.transferError, std::size(snap.transferError), TransferHud::kFallbackNoticeMarker);
        }
        else
        {
            CopyWideTruncated(snap.transferError, std::size(snap.transferError), Util::Utf8ToWide(clip.transfer.errorMessage));
        }
        CopyWideTruncated(snap.transferFirstPath, std::size(snap.transferFirstPath), Util::Utf8ToWide(clip.transfer.firstFinalizedPathUtf8));
        CopyWideTruncated(snap.transferDestDir, std::size(snap.transferDestDir), Util::Utf8ToWide(clip.transfer.destDirUtf8));

        auto transferPhaseRank = [](ClipboardSync::TransferPhase phase) noexcept -> int {
            switch (phase)
            {
            case ClipboardSync::TransferPhase::Running: return 0;
            case ClipboardSync::TransferPhase::Paused: return 1;
            case ClipboardSync::TransferPhase::Failed: return 2;
            case ClipboardSync::TransferPhase::Completed: return 3;
            default: return 4;
            }
        };
        auto allTransfers = m_clipSync->GetTransferSnapshots();
        std::stable_sort(allTransfers.begin(), allTransfers.end(), [&](auto const& a, auto const& b) {
            return transferPhaseRank(a.phase) < transferPhaseRank(b.phase);
        });
        int trCount = std::min(static_cast<int>(allTransfers.size()), TrayProtocol::MaxTransferSlots);
        snap.transferCount = trCount;
        for (int i = 0; i < trCount; ++i)
        {
            auto const& src = allTransfers[static_cast<size_t>(i)];
            auto& dst = snap.transfers[i];
            dst.slotId = src.slotId;
            dst.direction = static_cast<int>(src.direction);
            dst.phase = static_cast<int>(src.phase);
            dst.manifestFinal = src.manifestFinal;
            dst.isDropFallback = (src.phase == ClipboardSync::TransferPhase::Completed) && src.fallbackDefaultNotice;
            dst.capsuleVisible = src.capsuleVisible;
            dst.filesDone = src.filesDone;
            dst.totalFiles = src.totalFiles;
            dst.bytesDone = src.bytesDone;
            dst.totalBytes = src.totalBytes;
            dst.percent = src.percent;
            dst.bytesPerSec = src.ewmaBytesPerSec;
            dst.etaSeconds = src.etaSeconds;
            CopyWideTruncated(dst.headline, std::size(dst.headline), Util::Utf8ToWide(src.headline));
            CopyWideTruncated(dst.error, std::size(dst.error), Util::Utf8ToWide(src.errorMessage));
            CopyWideTruncated(dst.firstPath, std::size(dst.firstPath), Util::Utf8ToWide(src.firstFinalizedPathUtf8));
            CopyWideTruncated(dst.destDir, std::size(dst.destDir), Util::Utf8ToWide(src.destDirUtf8));
        }
    }
    else
    {
        snap.clipboardSyncEnabled = Config::ClipboardSyncEnabled();
    }

    // —— 填充 Soft KVM 跨屏键鼠与管理员计划任务提权 POD 快照 ——
    snap.kvmEnabled = m_softKvmConfig.enabled;
    snap.kvmState = m_softKvm ? static_cast<int>(m_softKvm->CurrentState()) : 0;
    snap.kvmProcessElevated = m_processElevated;
    snap.kvmElevatedTaskInstalled = m_elevatedTaskInstalled;
    snap.kvmIsController = true;
    snap.kvmCrossingActive = KvmCrossingActive();
    snap.kvmCursorLockedOnPeer = KvmCursorLockedOnPeer();
    snap.kvmPollingRateHz = snap.peerControlConnected ? KvmPollingRateHz() : 0;
    snap.kvmToggleModMask = m_softKvmConfig.toggleModMask;
    snap.kvmToggleVk = m_softKvmConfig.toggleVk;
    if (snap.kvmCursorLockedOnPeer)
    {
        std::string const focusHostId = m_softKvm ? m_softKvm->ActiveFocusHostId() : std::string{};
        std::wstring const focusName = (!focusHostId.empty() && focusHostId == m_peerConfig.localHostId)
            ? Util::Utf8ToWide(Config::LocalComputerNameUtf8())
            : KvmPeerDisplayName();
        CopyWideTruncated(snap.kvmLockedPeerName, std::size(snap.kvmLockedPeerName), focusName);
    }
    snap.kvmInputServiceInstalled = m_inputServiceStatus.installed;
    snap.kvmInputServiceRunning = m_inputServiceStatus.running;
    snap.kvmInputServiceConnected = m_inputServiceStatus.connected;
    snap.kvmInputServiceUiAccess = m_inputServiceStatus.uiAccessActive;
    snap.kvmInputServiceUpdateState = m_inputServiceStatus.updateState;
    snap.kvmInputServiceBusy = m_inputServiceBusy;
    snap.kvmUipiBlockedHint = m_inputServiceStatus.uipiBlockedHint;
    snap.kvmFirewallAllowed = m_firewallAllowed;
    snap.kvmFirewallBusy = m_firewallBusy;

    // —— 填充实屏校准会话 POD 快照 ——
    snap.screenCalibrationActive = m_calibrationActive;
    snap.screenCalibrationIsInitiator = IsScreenCalibrationInitiator();

    // —— 填充 Tier 0 内屏、智能音频路由、本地接缝重映射、多信任设备槽与诊断反馈 POD 快照 ——
    snap.hasBuiltinDisplay = m_hasBuiltinDisplay;
    snap.builtinBrightnessSupported = m_builtinBrightnessSupported;
    snap.builtinBrightness = std::clamp(m_builtinBrightness, 0, 100);
    CopyWideTruncated(snap.builtinDisplayName, std::size(snap.builtinDisplayName), m_builtinDisplayName);

    snap.audioRoutingMode = (m_audioRoutingMode == AudioVolumeRoutingMode::AlwaysControlCursorMonitor)
        ? TrayProtocol::AudioRoutingMode::AlwaysControlCursorMonitor
        : TrayProtocol::AudioRoutingMode::FollowActiveOutputDevice;
    snap.audioOutputCategory = ToProtocolAudioKind(m_activeAudioOutput.category);
    CopyWideTruncated(snap.audioOutputName, std::size(snap.audioOutputName), Util::Utf8ToWide(m_activeAudioOutput.friendlyName));

    snap.localSeamWarpEnabled = m_localSeamWarpEnabled;
    snap.localSeamWarpRecommended = m_localSeamWarpRecommended;

    int tpCount = std::min(static_cast<int>(m_trustedPeerSlots.size()), TrayProtocol::MaxTrustedPeers);
    snap.trustedPeerCount = tpCount;
    std::string const activePeerId = m_peerConfig.trustedPeer.has_value()
        ? m_peerConfig.trustedPeer->peerHostId
        : std::string{};
    for (int i = 0; i < tpCount; ++i)
    {
        auto const& src = m_trustedPeerSlots[static_cast<size_t>(i)];
        auto& dst = snap.trustedPeers[i];
        CopyAsciiTruncated(dst.hostId, std::size(dst.hostId), src.hostId);
        CopyWideTruncated(dst.hostName, std::size(dst.hostName), Util::Utf8ToWide(src.hostName.empty() ? src.hostId : src.hostName));
        CopyAsciiTruncated(dst.os, std::size(dst.os), src.os);
        CopyAsciiTruncated(dst.lastIp, std::size(dst.lastIp), src.lastIp);
        dst.isActive = (!activePeerId.empty() && src.hostId == activePeerId);
        dst.isConnected = (dst.isActive && m_peerState.controlConnected);
    }
    CopyWideTruncated(snap.diagnosticFeedback, std::size(snap.diagnosticFeedback), m_diagnosticFeedback);

    // —— Phase 5 跨设备三栏音频混合器 POD 投影 ——
    snap.showAudioMixerInPanel = m_showAudioMixerInPanel;
    snap.autoSpeakerAecEnabled = m_autoSpeakerAecEnabled;
    snap.aecCurrentlyActive = m_audioEngine ? m_audioEngine->IsAecCurrentlyActive() : false;
    snap.audioExpandedColumn = std::clamp(m_audioExpandedColumn, -1, 2);
    snap.audioViewMode = m_audioViewMode;
    snap.audioRouterExpanded = m_audioRouterExpanded;
    snap.audioMicExpanded = m_audioMicExpanded;
    CopyAsciiTruncated(snap.audioFocusedOutputId, std::size(snap.audioFocusedOutputId), m_audioFocusedOutputId);
    CopyAsciiTruncated(snap.focusedMicGlobalId, std::size(snap.focusedMicGlobalId), m_focusedMicGlobalId);
    snap.audioActiveMicLevelPermille = GetLiveAudioMicLevelPermille();
    auto const combinedCatalog = BuildCombinedAudioCatalog();
    std::string const localHostId = LocalAudioHostId();
    auto const onlineHostIds = OnlineAudioHostIds();
    std::string const defaultRenderUid = m_audioEngine
        ? m_audioEngine->GetDefaultRenderPlatformUid()
        : std::string{};

    bool activeMicIsRemote = false;
    if (m_audioState.activeMicGlobalId.has_value() && !m_audioState.activeMicGlobalId->empty())
    {
        std::string const& activeId = *m_audioState.activeMicGlobalId;
        for (auto const& d : combinedCatalog)
        {
            if (d.isInput && d.globalId == activeId)
            {
                activeMicIsRemote = (!d.hostId.empty() && d.hostId != localHostId);
                break;
            }
        }
        if (!activeMicIsRemote)
        {
            auto const sep = activeId.find("::");
            if (sep != std::string::npos)
            {
                std::string const prefix = activeId.substr(0u, sep);
                activeMicIsRemote = (!prefix.empty() && prefix != localHostId);
            }
        }
    }
    bool const localHasVirtualMic = m_localAudioCatalog.hasVirtualMicSink
        || (m_audioEngine && m_audioEngine->HasVirtualMicSink());
    bool const localRemoteMicBlockedByMissingDriver = activeMicIsRemote && !localHasVirtualMic;
    std::string projectedMicHint = m_audioMicHint;
    if (projectedMicHint.empty()
        && localRemoteMicBlockedByMissingDriver
        && AudioMixer::ResolveMicReceiveEnabled(m_audioState.micReceivers, localHostId))
    {
        projectedMicHint = "需安装 VB-Cable 虚拟声卡";
    }
    CopyAsciiTruncated(snap.audioMicHint, std::size(snap.audioMicHint), projectedMicHint);

    std::string const audioSyncHint = (m_audioEngine && m_audioEngine->IsLevel3VirtualBusUnavailableHint())
        ? std::string("多设备含默认输出需虚拟声卡对齐")
        : std::string{};
    CopyAsciiTruncated(snap.audioSyncHint, std::size(snap.audioSyncHint), audioSyncHint);
    CopyAsciiTruncated(snap.localVirtualMicName, std::size(snap.localVirtualMicName), m_localAudioCatalog.virtualMicName);

    // 1. 麦克风列表（按物理连接归属主机固定分组与排序，切麦永不跳动）
    std::vector<AudioMixer::AudioEndpointDescriptor> mics;
    mics.reserve(combinedCatalog.size());
    for (auto const& d : combinedCatalog)
    {
        if (!d.isInput || !d.isOnline) continue;
        mics.push_back(d);
    }
    AudioMixer::SortEndpointsByPhysicalHostStable(mics, localHostId);

    int micIdx = 0;
    for (auto const& d : mics)
    {
        if (micIdx >= TrayProtocol::MaxAudioMics) break;
        auto& slot = snap.audioMics[micIdx++];
        CopyAsciiTruncated(slot.globalId, std::size(slot.globalId), d.globalId);
        CopyAsciiTruncated(slot.hostId, std::size(slot.hostId), d.hostId);
        CopyAsciiTruncated(slot.name, std::size(slot.name), d.displayName);
        CopyAsciiTruncated(slot.hostShortName, std::size(slot.hostShortName), d.hostShortName);
        slot.kind = static_cast<int>(d.kind);
        slot.online = d.isOnline;
        slot.isActive = m_audioState.activeMicGlobalId.has_value() && (*m_audioState.activeMicGlobalId == d.globalId);
        if (auto it = m_audioState.micStates.find(d.globalId); it != m_audioState.micStates.end())
        {
            slot.volume = std::clamp(it->second.volume, 0, 100);
            slot.muted = it->second.muted;
        }
        else
        {
            slot.volume = AudioMixer::kDefaultMicRestoreVolume;
            slot.muted = false;
        }
    }
    snap.audioMicCount = micIdx;

    // 2. 在线电脑主机列表（本机 + 已连对端）
    int hostIdx = 0;
    auto pushHostSlot = [&](std::string const& hid, std::string const& fullName, std::string const& shortName,
                            std::string const& osLabel, bool hasVirtualMic, bool isLocal, bool online) {
        if (hid.empty() || hostIdx >= TrayProtocol::MaxAudioHosts) return;
        auto& slot = snap.audioHosts[hostIdx++];
        CopyAsciiTruncated(slot.hostId, std::size(slot.hostId), hid);
        CopyAsciiTruncated(slot.name, std::size(slot.name), fullName);
        CopyAsciiTruncated(slot.shortName, std::size(slot.shortName), shortName);
        CopyAsciiTruncated(slot.osLabel, std::size(slot.osLabel), osLabel);
        slot.hasVirtualMicSink = hasVirtualMic;
        slot.isLocal = isLocal;
        slot.online = online;
        if (auto it = m_audioState.hostSources.find(hid); it != m_audioState.hostSources.end())
        {
            auto normalized = it->second;
            AudioMixer::NormalizeHostSourceState(normalized);
            slot.volume = normalized.volume;
            slot.muted = false;
        }
        else
        {
            slot.volume = 100;
            slot.muted = false;
        }
        bool const rawReceives = AudioMixer::ResolveMicReceiveEnabled(m_audioState.micReceivers, hid);
        slot.receivesActiveMic = (isLocal && localRemoteMicBlockedByMissingDriver) ? false : rawReceives;
    };

    std::string const localName = Config::LocalComputerNameUtf8();
    pushHostSlot(
        localHostId,
        localName.empty() ? std::string("Windows PC") : localName,
        LocalAudioHostShortName(),
        "Win 11",
        m_localAudioCatalog.hasVirtualMicSink,
        true,
        true);

    if (m_peerState.controlConnected && !m_peerState.peerHostId.empty())
    {
        bool remoteHasVirtual = false;
        if (auto it = m_remoteAudioCatalogs.find(m_peerState.peerHostId); it != m_remoteAudioCatalogs.end())
        {
            remoteHasVirtual = it->second.hasVirtualMicSink;
        }
        std::string peerName = m_peerState.peerHostName.empty() ? std::string("Peer") : m_peerState.peerHostName;
        std::string peerOs = PhysicalTopology::Detail::IsMacOsTag(m_peerState.peerOs) ? "macOS" : "Win 11";
        pushHostSlot(
            m_peerState.peerHostId,
            peerName,
            peerName,
            peerOs,
            remoteHasVirtual,
            false,
            true);
    }
    snap.audioHostCount = hostIdx;

    // 3. 发声设备列表（物理拓扑动态归一：隐藏非活跃共享/关闭端口，按物理显示器投影展示名，按物理连接归属主机固定分组与排序）
    auto const resolvedTopoForAudio = BuildResolvedPhysicalTopology();
    auto const topoAudioProj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(
        combinedCatalog,
        resolvedTopoForAudio);
    std::vector<AudioMixer::AudioEndpointDescriptor> outputs;
    outputs.reserve(combinedCatalog.size());
    for (auto const& d : combinedCatalog)
    {
        if (d.isInput) continue;
        if (!d.isOnline && !d.isSuspendedByDisconnect) continue;
        if (!topoAudioProj.IsEndpointVisible(d.globalId)) continue;
        AudioMixer::AudioEndpointDescriptor projected = d;
        projected.displayName = topoAudioProj.ProjectedNameFor(d);
        outputs.push_back(std::move(projected));
    }
    AudioMixer::SortEndpointsByPhysicalHostStable(outputs, localHostId);

    int outIdx = 0;
    for (auto const& d : outputs)
    {
        if (outIdx >= TrayProtocol::MaxAudioOutputs) break;
        auto& slot = snap.audioOutputs[outIdx++];
        CopyAsciiTruncated(slot.globalId, std::size(slot.globalId), d.globalId);
        CopyAsciiTruncated(slot.hostId, std::size(slot.hostId), d.hostId);
        CopyAsciiTruncated(slot.name, std::size(slot.name), d.displayName);
        CopyAsciiTruncated(slot.hostShortName, std::size(slot.hostShortName), d.hostShortName);
        slot.kind = static_cast<int>(d.kind);
        slot.gainMode = static_cast<int>(d.gainMode);
        slot.online = d.isOnline;
        slot.suspendedByDisconnect = d.isSuspendedByDisconnect && AudioMixer::IsPersonalHeadphoneOutput(d.kind);
        slot.isDefaultSystemOutput = (d.hostId == localHostId && !defaultRenderUid.empty() && d.platformUid == defaultRenderUid);
        auto const routedHosts = AudioMixer::StateReducer::ResolveEffectiveRoutedHosts(
            m_audioState, d.globalId, onlineHostIds);
        uint32_t routedMask = 0u;
        for (int hi = 0; hi < snap.audioHostCount && hi < 32; ++hi)
        {
            std::string const slotHostId(snap.audioHosts[hi].hostId);
            if (std::find(routedHosts.begin(), routedHosts.end(), slotHostId) != routedHosts.end())
            {
                routedMask |= (1u << static_cast<uint32_t>(hi));
            }
        }
        slot.routedHostsMask = routedMask;
        if (auto it = m_audioState.outputDevices.find(d.globalId); it != m_audioState.outputDevices.end())
        {
            slot.volume = std::clamp(it->second.volume, 0, 100);
            slot.muted = it->second.muted;
        }
        else
        {
            slot.volume = 50;
            slot.muted = false;
        }
    }
    snap.audioOutputCount = outIdx;

    return snap;
}

void AppState::CancelDrags()
{
    if (auto* entry = ActiveEntry())
    {
        if (m_draggingVolume) entry->volumeHoldUntil = {};
        if (m_draggingBacklight) entry->backlightHoldUntil = {};
    }
    m_draggingVolume = false;
    m_draggingBacklight = false;
    m_masterDragStartVolumes.clear();
}

void AppState::AddChangeHandler(std::function<void()> handler)
{
    if (handler)
    {
        m_handlers.push_back(std::move(handler));
    }
}

void AppState::Post(std::function<void()> callback)
{
    if (m_dispatch)
    {
        m_dispatch(std::move(callback));
    }
}

void AppState::Notify()
{
    PublishHardwareInputs();
    RefreshVolumeHookCache();
    for (auto const& handler : m_handlers)
    {
        handler();
    }
}

void AppState::EnsureBleManager()
{
    if (m_bleManager)
    {
        return;
    }
    m_bleManager = std::make_unique<BleManager>();
    std::weak_ptr<AppState> weak = weak_from_this();

    m_bleManager->OnStatus = [weak, dispatch = m_dispatch](
        std::string const& monitorId,
        BleStatus status,
        std::optional<int> latencyMs) {
        dispatch([weak, monitorId, status, latencyMs] {
            if (auto self = weak.lock())
            {
                self->HandleBleStatus(monitorId, status, latencyMs);
            }
        });
    };

    m_bleManager->OnIdentify = [weak, dispatch = m_dispatch](
        std::string const& monitorId,
        std::optional<std::string> const& deviceId,
        std::string const& bleAddress) {
        dispatch([weak, monitorId, deviceId, bleAddress] {
            if (auto self = weak.lock())
            {
                self->HandleBleIdentify(monitorId, deviceId, bleAddress);
            }
        });
    };

    m_bleManager->OnState = [weak, dispatch = m_dispatch](
        std::string const& monitorId,
        BleProtocol::Response const& response) {
        dispatch([weak, monitorId, response] {
            if (auto self = weak.lock())
            {
                self->HandleBleState(monitorId, response);
            }
        });
    };
}

void AppState::ReloadProfiles()
{
    m_syncInputSwitch = Config::SyncInputSwitch();
    m_showPictureControls = Config::ShowPictureControlsInPanel();
    m_showDisplayCard = Config::ShowDisplayCardInPanel();
    m_showAudioMixerInPanel = Config::ShowAudioMixerInPanel();
    m_autoSpeakerAecEnabled = Config::AutoSpeakerAecEnabled();
    m_audioExpandedColumn = Config::GetAudioExpandedColumn();
    m_audioViewMode = static_cast<TrayProtocol::AudioRouterViewMode>(Config::GetAudioRouterViewMode());
    m_audioRouterExpanded = Config::GetAudioRouterExpanded();
    m_audioMicExpanded = Config::GetAudioMicExpanded();
    m_audioFocusedOutputId = Config::GetAudioFocusedOutputId();
    m_offHostAutoDisconnectEnabled = true;
    auto profiles = Config::LoadMonitors();
    auto selectedId = Config::SelectedMonitorId();

    std::vector<std::shared_ptr<MonitorEntry>> updated;
    updated.reserve(profiles.size());

    for (auto const& profile : profiles)
    {
        std::shared_ptr<MonitorEntry> matched;
        for (auto it = m_monitors.begin(); it != m_monitors.end(); ++it)
        {
            if ((*it)->profile.id == profile.id)
            {
                matched = *it;
                m_monitors.erase(it);
                break;
            }
        }

        if (matched)
        {
            bool transportChanged =
                matched->profile.bleEnabled != profile.bleEnabled ||
                matched->profile.bleToken != profile.bleToken ||
                matched->profile.bleDeviceId != profile.bleDeviceId ||
                matched->profile.bleAddress != profile.bleAddress ||
                matched->profile.adbEnabled != profile.adbEnabled ||
                matched->profile.NormalizedAdbAddress() != profile.NormalizedAdbAddress();
            if (transportChanged || matched->profile.linkedDisplayKey != profile.linkedDisplayKey)
            {
                if (m_handoff) m_handoff->Cancel();
                matched->handoffKey = ++m_nextHandoffKey;
                matched->lastVerifiedReturnInput = 0;
            }
            matched->profile = profile;
            if (transportChanged && m_initialized)
            {
                StartEntry(matched);
            }
            updated.push_back(std::move(matched));
        }
        else
        {
            auto entry = std::make_shared<MonitorEntry>();
            entry->profile = profile;
            entry->handoffKey = ++m_nextHandoffKey;
            entry->bleHealth.configured = profile.HasValidBle();
            entry->adbHealth.configured = profile.HasValidAdb();
            RecomputeRouting(*entry);
            if (m_initialized)
            {
                StartEntry(entry);
            }
            updated.push_back(std::move(entry));
        }
    }

    // 保留已有的非智能外接屏合成条目（由 ApplyDisplayMapping 统一对账与去留），仅停止已删除的智能显示器会话
    std::vector<std::shared_ptr<MonitorEntry>> existingSynthetic;
    for (auto const& removed : m_monitors)
    {
        if (removed->isSyntheticExternal)
        {
            existingSynthetic.push_back(removed);
        }
        else
        {
            if (m_handoff) m_handoff->Cancel();
            StopEntry(removed);
        }
    }
    for (auto& synth : existingSynthetic)
    {
        updated.push_back(std::move(synth));
    }

    m_monitors = std::move(updated);
    bool const mappingChanged = ApplyDisplayMapping();
    m_selectedIndex = 0;
    if (selectedId)
    {
        for (size_t i = 0; i < m_monitors.size(); ++i)
        {
            if (m_monitors[i]->profile.id == *selectedId)
            {
                m_selectedIndex = static_cast<int>(i);
                break;
            }
        }
    }
    if (!m_monitors.empty() &&
        (!selectedId || m_monitors[static_cast<size_t>(m_selectedIndex)]->profile.id != *selectedId))
    {
        Config::SetSelectedMonitorId(m_monitors[static_cast<size_t>(m_selectedIndex)]->profile.id);
    }
    if (m_initialized)
    {
        if (mappingChanged)
        {
            ReconcileAllPortHosts(true);
        }
        ReconcileOffHostDisconnect();
    }
}

void AppState::RefreshDdcDisplayKeyMap()
{
    std::unordered_map<std::wstring, std::wstring> next;
    next.reserve(m_displays.size());
    for (auto const& disp : m_displays)
    {
        if (disp.stableKey.empty() || disp.gdiDeviceName.empty())
        {
            continue;
        }
        std::wstring normKey = OffHostDisconnect::Detail::NormalizeDisplayKey(disp.stableKey);
        if (!normKey.empty())
        {
            next.insert_or_assign(std::move(normKey), disp.gdiDeviceName);
        }
    }
    std::lock_guard<std::mutex> lk(m_ddcDisplayKeyMapMutex);
    m_ddcDisplayKeyMap.swap(next);
}

void AppState::EnsureDdcManager()
{
    if (!m_ddcManager)
    {
        m_ddcManager = std::make_unique<DdcMonitor::Manager>();
    }
}

void AppState::RefreshDdcResolvedInputs(MonitorEntry& entry) const
{
    std::wstring edidHwId = SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(entry.physicalDisplayKey);
    std::vector<uint16_t> caps16 = entry.ddcCapInputCodes16;
    if (caps16.empty() && !entry.ddcCapInputCodes.empty())
    {
        caps16.reserve(entry.ddcCapInputCodes.size());
        for (uint8_t c : entry.ddcCapInputCodes) caps16.push_back(static_cast<uint16_t>(c));
    }
    std::optional<DdcProtocol::DdcInputPortSpec> anchoredSpec = entry.anchoredLocalInputSpec;
    if (!anchoredSpec.has_value() && entry.extPref.anchoredLocalInputCode.has_value()
        && DdcProtocol::IsValidInputPortValue(*entry.extPref.anchoredLocalInputCode))
    {
        anchoredSpec = DdcProtocol::DdcInputPortSpec::Standard(*entry.extPref.anchoredLocalInputCode);
    }
    entry.ddcResolvedInputs = DdcProtocol::BuildResolvedInputPorts16(
        caps16,
        edidHwId,
        entry.extPref.customInputPorts,
        anchoredSpec);
}

void AppState::ProbeDdcForEntry(std::shared_ptr<MonitorEntry> const& entry)
{
    if (!entry || !entry->isSyntheticExternal || !entry->hasPhysicalDisplay || entry->gdiDeviceName.empty())
    {
        return;
    }
    EnsureDdcManager();
    entry->ddcProbing = true;
    uint64_t generation = ++entry->connectionGeneration;
    std::wstring key = entry->physicalDisplayKey;
    std::wstring gdi = entry->gdiDeviceName;
    int seedBrightness = entry->extPref.cachedBrightness;
    int seedVolume = entry->extPref.cachedVolume;

    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    m_ddcManager->ProbeDisplayAsync(key, gdi, seedBrightness, seedVolume,
        [weakSelf, entry, generation, dispatch](DdcProtocol::DdcProbeResult res) {
            dispatch([weakSelf, entry, generation, res = std::move(res)]() mutable {
                auto self = weakSelf.lock();
                if (!self || entry->connectionGeneration != generation || !entry->hasPhysicalDisplay)
                {
                    return;
                }
                entry->ddcProbing = false;
                entry->ddcProbed = true;
                entry->ddcHardwareSupported = res.ddcSupported;
                entry->ddcBrightness = res.brightness;
                entry->ddcContrast = res.contrast;
                entry->ddcVolume = res.volume;
                entry->ddcMute.supportsVcpMute = res.supportsVcpMute;
                entry->ddcMute.muted = res.muted;
                entry->ddcMute.volumePercent = res.volume.cachedPercent;
                entry->ddcMute.restoreVolumePercent = std::max(1, res.volume.cachedPercent);
                entry->ddcCapInputCodes = std::move(res.capabilitiesInputCodes);
                entry->ddcCapInputCodes16 = std::move(res.capabilitiesInputCodes16);
                if (entry->ddcCapInputCodes16.empty() && !entry->ddcCapInputCodes.empty())
                {
                    for (uint8_t c : entry->ddcCapInputCodes) entry->ddcCapInputCodes16.push_back(static_cast<uint16_t>(c));
                }
                entry->anchoredLocalInputSpec = res.anchoredLocalInputSpec;
                entry->ddcInputSupported = res.supportsInputSwitch;

                bool prefDirty = false;
                std::optional<uint16_t> observedAnchoredCode = res.anchoredLocalInputCode;
                if (!observedAnchoredCode.has_value()
                    && res.anchoredLocalInputSpec.has_value()
                    && res.anchoredLocalInputSpec->vcpOpcode == DdcProtocol::kVcpInputSource
                    && res.anchoredLocalInputSpec->value > 0u
                    && res.anchoredLocalInputSpec->value <= 0xFFu)
                {
                    observedAnchoredCode = res.anchoredLocalInputSpec->value;
                }
                if (observedAnchoredCode.has_value()
                    && entry->extPref.anchoredLocalInputCode != observedAnchoredCode)
                {
                    entry->extPref.anchoredLocalInputCode = observedAnchoredCode;
                    prefDirty = true;
                }

                auto prevBackend = entry->backendKind;
                auto const* disp = self->FindCachedDisplay(entry->physicalDisplayKey);
                self->RecomputeEntryControlTier(*entry, disp);

                if (prevBackend == SystemDisplay::DisplayBackendKind::SoftwareGamma
                    && entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc
                    && !entry->isScreenOff && !entry->gdiDeviceName.empty())
                {
                    // 探测确认支持硬件 DDC 后，清理此前 SoftwareGamma / Alpha 调光层
                    SystemDisplay::GammaBlanker::Instance().Restore(entry->gdiDeviceName);
                    AlphaDimmingOverlay::OverlayManager::Instance().Restore(entry->gdiDeviceName);
                }

                if (entry->controlTier == SystemDisplay::DisplayControlTier::Tier2Ddc)
                {
                    entry->backlight = entry->ddcBrightness.cachedPercent;
                    entry->lastKnownBacklight = entry->ddcBrightness.cachedPercent;
                    if (entry->ddcVolume.supported)
                    {
                        entry->volume = entry->ddcVolume.cachedPercent;
                        entry->lastKnownVolume = entry->ddcVolume.cachedPercent;
                        entry->volumeMax = 100.0;
                        entry->muted = entry->ddcMute.muted;
                    }
                }
                else if (entry->controlTier == SystemDisplay::DisplayControlTier::Tier4AlphaOverlay)
                {
                    int currentAlphaB = AlphaDimmingOverlay::OverlayManager::Instance().CurrentBrightness(entry->gdiDeviceName);
                    entry->backlight = currentAlphaB;
                    entry->lastKnownBacklight = currentAlphaB;
                }
                else
                {
                    int currentGamma = SystemDisplay::GammaBlanker::Instance().CurrentBrightness(entry->gdiDeviceName);
                    entry->backlight = currentGamma;
                    entry->lastKnownBacklight = currentGamma;
                }

                self->RefreshDdcResolvedInputs(*entry);
                if (prefDirty)
                {
                    Config::UpsertExternalDisplayPref(entry->extPref);
                }
                self->SendPeerTopologyIfConnected();

                std::string probeLabel = entry->extPref.edidHardwareId;
                if (probeLabel.empty())
                {
                    std::wstring const& fallbackWide = !entry->gdiDeviceName.empty()
                        ? entry->gdiDeviceName
                        : (!entry->physicalDisplayKey.empty() ? entry->physicalDisplayKey : entry->profile.name);
                    probeLabel = Util::WideToUtf8(fallbackWide);
                }
                if (probeLabel.empty())
                {
                    probeLabel = entry->profile.id.empty() ? std::string("unknown") : entry->profile.id;
                }

                MiDisplay::AppLogger::Shared().Info(
                    "DDC probe finished for " + probeLabel
                        + ": tier=" + std::to_string(static_cast<int>(entry->controlTier))
                        + " ddc=" + (entry->ddcHardwareSupported ? "1" : "0")
                        + " contrast=" + (entry->ddcContrast.supported ? "1" : "0")
                        + " vol=" + (entry->ddcVolume.supported ? "1" : "0")
                        + " inputs=" + std::to_string(entry->ddcResolvedInputs.size()),
                    MiDisplay::LogCategory::Topology);
                self->Notify();
            });
        });
}

void AppState::StartEntry(std::shared_ptr<MonitorEntry> const& entry)
{
    if (entry->isSyntheticExternal)
    {
        ProbeDdcForEntry(entry);
        return;
    }
    ++entry->connectionGeneration;
    entry->sourceSwitchGeneration = 0;
    entry->pendingLocalSwitchTarget.reset();
    entry->pendingLocalSwitchExpiresAt = {};
    m_lastDeferredReconnectSigByMonitorId.erase(entry->profile.id);
    bool keepSoftDisconnectPin = false;
    if (entry->isAutoSoftDisconnected && !entry->pinnedDisplayKey.empty())
    {
        if (SystemDisplay::CcdSoftDisconnectManager::Instance().SoftReconnect(entry->pinnedDisplayKey))
        {
            m_lastSoftReconnectAtMs = MonotonicNowMs();
            ClearEntrySoftDisconnectPin(*entry);
            m_offHostCoordinator.NotifyReconnectSucceeded(entry->profile.id);
        }
        else
        {
            keepSoftDisconnectPin = true;
            MiDisplay::AppLogger::Shared().Warn(
                "StartEntry SoftReconnect deferred; preserving soft-disconnect pin for monitor=" + entry->profile.id,
                MiDisplay::LogCategory::Topology);
        }
    }
    if (entry->adbVolumeQueue)
    {
        entry->adbVolumeQueue->Cancel();
        entry->adbVolumeQueue.reset();
    }
    entry->bleVolumeInFlight = false;
    entry->pendingBleVolume.reset();
    ++entry->bleDebounceToken;

    entry->jarReady = false;
    entry->adbMissing = false;
    entry->adbError.clear();
    entry->bleError.clear();
    entry->currentSource.reset();
    // 重新连接 / 重新配置会点亮显示器：清除软熄屏态并恢复 Gamma，作废尚未发出的防抖背光写入
    ++entry->backlightWriteToken;
    RestoreGamma(*entry);
    entry->screenOff.Reset();
    entry->isScreenOff = false;
    entry->lastKnownBacklight = -1;
    entry->lastKnownVolume = -1;
    entry->volume = 0;
    entry->volumeMax = 100;
    entry->backlight = 0;
    entry->pictureMode = -1;
    entry->rawPictureMode = -1;
    entry->isHdr = false;
    entry->localDimming = -1;
    entry->pictureHoldUntil = {};
    entry->dimmingHoldUntil = {};
    entry->muted = false;
    entry->volumeHoldUntil = {};
    entry->backlightHoldUntil = {};
    entry->lastAdbProbeAt = {};
    if (!entry->isAutoSoftDisconnected)
    {
        entry->lockedLocalPort.reset();
    }
    else if (!entry->lockedLocalPort.has_value() && entry->pinnedLocalPort.has_value())
    {
        entry->lockedLocalPort = entry->pinnedLocalPort;
    }
    entry->publishedPortHostLease = false;
    entry->blePortHostUnsupported = false;
    entry->rawPortHosts.clear();
    entry->portHosts.clear();
    entry->peerClaimedPorts.clear();
    entry->pluggedPorts.reset();
    entry->supportedInputsMask = BleProtocol::kDefaultSupportedInputsMask;
    entry->blePortLeases.clear();
    entry->lastPortHostClaimAt = {};
    entry->lastClaimedPort.reset();
    entry->bleSmoothedMs.reset();
    entry->adbSmoothedMs.reset();
    entry->lastBleStatePollAt = {};

    entry->bleHealth = BleProtocol::TransportHealth{ entry->profile.HasValidBle(), false, std::nullopt, {} };
    entry->adbHealth = BleProtocol::TransportHealth{ entry->profile.HasValidAdb(), false, std::nullopt, {} };

    if (entry->profile.HasValidBle())
    {
        EnsureBleManager();
        m_bleManager->SetTarget(BleTarget{
            entry->profile.id,
            entry->profile.bleToken,
            entry->profile.bleDeviceId,
            entry->profile.bleAddress
        });
    }
    else
    {
        if (m_bleManager)
        {
            m_bleManager->RemoveTarget(entry->profile.id);
        }
        entry->bleStatus = entry->profile.bleEnabled ? BleStatus::InvalidToken : BleStatus::Stopped;
    }

    RecomputeRouting(*entry);

    if (entry->profile.HasValidAdb())
    {
        ProbeAdbForEntry(entry, true);
    }
    if (keepSoftDisconnectPin && m_initialized)
    {
        ReconcileOffHostDisconnect();
    }
}

void AppState::StopEntry(std::shared_ptr<MonitorEntry> const& entry)
{
    ++entry->connectionGeneration;
    entry->pendingLocalSwitchTarget.reset();
    entry->pendingLocalSwitchExpiresAt = {};
    m_lastDeferredReconnectSigByMonitorId.erase(entry->profile.id);
    if (entry->isAutoSoftDisconnected && !entry->pinnedDisplayKey.empty())
    {
        SystemDisplay::CcdOperationDiagnostics ccdDiag{};
        bool const restored = SystemDisplay::CcdSoftDisconnectManager::Instance().SoftReconnect(entry->pinnedDisplayKey, &ccdDiag);
        if (restored)
        {
            m_lastSoftReconnectAtMs = MonotonicNowMs();
        }
        else
        {
            MiDisplay::AppLogger::Shared().Warn(
                "StopEntry failed to restore soft-disconnected display for monitor=" + entry->profile.id
                    + " branch=" + (ccdDiag.branch.empty() ? std::string("none") : ccdDiag.branch)
                    + " status=" + std::to_string(ccdDiag.lastStatus),
                MiDisplay::LogCategory::Topology);
            SystemDisplay::CcdSoftDisconnectManager::Instance().ForgetDisconnected(entry->pinnedDisplayKey);
        }
        ClearEntrySoftDisconnectPin(*entry);
        m_offHostCoordinator.NotifyReconnectSucceeded(entry->profile.id);
    }
    if (entry->adbVolumeQueue)
    {
        entry->adbVolumeQueue->Cancel();
        entry->adbVolumeQueue.reset();
    }
    entry->pendingBleVolume.reset();
    ++entry->bleDebounceToken;
    ++entry->backlightWriteToken;
    RestoreGamma(*entry);
    entry->screenOff.Reset();
    entry->isScreenOff = false;
    if (m_bleManager)
    {
        m_bleManager->RemoveTarget(entry->profile.id);
    }
}

void AppState::RecomputeRouting(MonitorEntry& entry, std::optional<BleProtocol::TransportKind> failedPrimary)
{
    entry.bleHealth.configured = entry.profile.HasValidBle();
    entry.adbHealth.configured = entry.profile.HasValidAdb();
    auto selection = BleProtocol::TransportRouter::Select(entry.bleHealth, entry.adbHealth, failedPrimary);

    // BLE 优先粘性迟滞（与 macOS 对齐）：两通道均在线时，延迟为 EWMA 平滑值，BLE 默认保持主通道，
    // 仅当 BLE 严重退化且 ADB 明显更优时才切 ADB，避免 30s 心跳采样横跳。
    bool bleReady = entry.bleHealth.configured && entry.bleHealth.online &&
                    failedPrimary != BleProtocol::TransportKind::Bluetooth;
    bool adbReady = entry.adbHealth.configured && entry.adbHealth.online &&
                    failedPrimary != BleProtocol::TransportKind::Adb;
    if (bleReady && adbReady)
    {
        bool adbWasPrimary = entry.selection.primary == BleProtocol::TransportKind::Adb;
        int degradedThreshold = adbWasPrimary ? kBleDegradedWhileRecoveringMs : kBleDegradedWhilePrimaryMs;
        bool preferAdb = false;
        if (entry.bleHealth.latencyMs && entry.adbHealth.latencyMs)
        {
            int bleMs = *entry.bleHealth.latencyMs;
            int adbMs = *entry.adbHealth.latencyMs;
            preferAdb = bleMs > degradedThreshold && adbMs + kAdbAdvantageMs < bleMs;
        }
        selection.primary = preferAdb ? BleProtocol::TransportKind::Adb : BleProtocol::TransportKind::Bluetooth;
        selection.standbyOnline = preferAdb ? BleProtocol::TransportKind::Bluetooth : BleProtocol::TransportKind::Adb;
        selection.configuredBackup = selection.standbyOnline;
    }
    entry.selection = selection;
}

void AppState::MarkPrimaryFailed(MonitorEntry& entry, BleProtocol::TransportKind kind)
{
    if (kind == BleProtocol::TransportKind::Bluetooth)
    {
        entry.bleHealth.online = false;
        entry.bleHealth.latencyMs.reset();
        entry.bleSmoothedMs.reset();
    }
    else
    {
        entry.adbHealth.online = false;
        entry.adbHealth.latencyMs.reset();
        entry.adbSmoothedMs.reset();
    }
    RecomputeRouting(entry, kind);
    Notify();
}

void AppState::HandleBleStatus(std::string const& monitorId, BleStatus status, std::optional<int> latencyMs)
{
    auto* entry = FindEntry(monitorId);
    if (!entry)
    {
        return;
    }

    BleStatus const prevStatus = entry->bleStatus;
    bool const wasOnline = entry->bleHealth.online;
    entry->bleStatus = status;
    if (status != BleStatus::Ready)
    {
        entry->bleError.clear();
        entry->pendingBleVolume.reset();
        entry->bleVolumeInFlight = false;
        ++entry->bleDebounceToken;
    }

    if (status == BleStatus::Ready && !entry->bleRepairing)
    {
        entry->bleRepairMessage.clear();
    }
    entry->bleHealth.configured = entry->profile.HasValidBle();
    entry->bleHealth.online = (status == BleStatus::Ready);
    bool const nowOnline = entry->bleHealth.online;
    bool const enteredCriticalError = (status != prevStatus)
        && (status == BleStatus::AuthFailed
            || status == BleStatus::Unavailable
            || status == BleStatus::PoweredOff);
    if (wasOnline != nowOnline || enteredCriticalError)
    {
        std::string const devId = BleProtocol::NormalizeDeviceId(entry->profile.bleDeviceId).value_or("-");
        std::ostringstream oss;
        oss << "BLE state transition monitor=" << entry->profile.id
            << " deviceId=" << devId
            << " status=" << BleStatusTag(prevStatus) << "->" << BleStatusTag(status)
            << " online=" << (wasOnline ? 1 : 0) << "->" << (nowOnline ? 1 : 0);
        if (latencyMs.has_value())
        {
            oss << " rttMs=" << *latencyMs;
        }
        if (enteredCriticalError)
        {
            MiDisplay::AppLogger::Shared().Warn(oss.str(), MiDisplay::LogCategory::Ble);
        }
        else
        {
            MiDisplay::AppLogger::Shared().Info(oss.str(), MiDisplay::LogCategory::Ble);
        }
    }
    if (status == BleStatus::Ready)
    {
        entry->blePortHostUnsupported = false;
        if (latencyMs)
        {
            ApplyLatencySample(entry->bleSmoothedMs, entry->bleHealth.latencyMs, latencyMs);
        }
    }
    else
    {
        entry->bleHealth.latencyMs.reset();
        entry->bleSmoothedMs.reset();
        if (wasOnline && entry->profile.HasValidAdb())
        {
            // 蓝牙断线时立即唤醒 ADB 全量探测无缝接管
            for (auto const& sharedEntry : m_monitors)
            {
                if (sharedEntry.get() == entry)
                {
                    ProbeAdbForEntry(sharedEntry, true);
                    break;
                }
            }
        }
    }

    RecomputeRouting(*entry);
    ReconcileOffHostDisconnect();
    if (wasOnline != nowOnline && entry->hasPhysicalDisplay)
    {
        SyncAudioMixerRoutingAndHardware();
        SendAudioCatalogSyncToPeer();
    }
    Notify();
}

void AppState::HandleBleIdentify(
    std::string const& monitorId,
    std::optional<std::string> const& deviceId,
    std::string const& bleAddress)
{
    if (auto* entry = FindEntry(monitorId))
    {
        if (deviceId && !deviceId->empty())
        {
            entry->profile.bleDeviceId = *deviceId;
        }
        if (!bleAddress.empty())
        {
            entry->profile.bleAddress = bleAddress;
        }
    }
    Config::UpdateMonitorBleIdentity(monitorId, deviceId, bleAddress);
}

void AppState::HandleBleState(std::string const& monitorId, BleProtocol::Response const& response)
{
    std::shared_ptr<MonitorEntry> sharedEntry;
    for (auto const& item : m_monitors)
    {
        if (item->profile.id == monitorId)
        {
            sharedEntry = item;
            break;
        }
    }
    if (!sharedEntry)
    {
        return;
    }
    int const prevKnownVol = sharedEntry->lastKnownVolume;
    ApplyBleResponseToEntry(*sharedEntry, response);
    if (sharedEntry->hasPhysicalDisplay && prevKnownVol < 0 && sharedEntry->lastKnownVolume >= 0)
    {
        SyncAudioMixerRoutingAndHardware();
        SendAudioCatalogSyncToPeer();
    }
    Notify();

    if (response.cmd == BleProtocol::CommandName::State && response.ok)
    {
        // 旧版 BLE APK 的 STATE 不含 ports 字段：即便本机未物理连线（无线只读，action == None），
        // 也应标记 blePortHostUnsupported 并回退 SyncPortHostViaAdb 读取远端主机接口状态（与 macOS 一致）
        bool legacyWithoutPorts = !response.portHosts.has_value();
        sharedEntry->blePortHostUnsupported = legacyWithoutPorts;
        if (legacyWithoutPorts && sharedEntry->profile.HasValidAdb())
        {
            TryBackgroundUpgradeMonitorApk(sharedEntry);
        }
        ReconcilePortHostForEntry(sharedEntry, legacyWithoutPorts);
    }
    ReconcileOffHostDisconnect();
}

void AppState::ApplyBleResponseToEntry(MonitorEntry& entry, BleProtocol::Response const& response)
{
    auto now = std::chrono::steady_clock::now();
    bool isActive = (ActiveEntry() == &entry);

    if (response.supportedInputs.has_value())
    {
        entry.supportedInputsMask = response.SupportedInputsMask();
    }
    if (response.portLeaseDetails.has_value())
    {
        // 保存含 hostId 的 BLE 租约：作为归属引擎 existingLeases，消除 45s TTL 重启自锁并激活 DP -> HDMI 转接线回退
        entry.blePortLeases = PortHostSync::LeasesFromBleResponse(response);
    }
    else if (response.portHosts.has_value())
    {
        entry.blePortLeases.clear();
    }

    if (response.pluggedPorts.has_value())
    {
        entry.rawHardwarePluggedPorts = *response.pluggedPorts;
        entry.pluggedPorts = *response.pluggedPorts;
        // 软断开期间显卡关闭 TMDS/DP 输出可能令显示器 TvInputManager 误报本机端口无信号：只要物理线未拔除，保留钉住端口在 plugged 集合内
        if (entry.isAutoSoftDisconnected && entry.pinnedLocalPort.has_value())
        {
            auto& vec = *entry.pluggedPorts;
            if (std::find(vec.begin(), vec.end(), *entry.pinnedLocalPort) == vec.end())
            {
                vec.push_back(*entry.pinnedLocalPort);
            }
        }
    }
    RefreshEntryPeerClaimedPorts(entry);
    if (response.portHosts.has_value())
    {
        entry.rawPortHosts = PortHostSync::FilterPortHostsByPlugged(*response.portHosts, entry.pluggedPorts);
        entry.portHosts = ApplyPeerClaimsOverlayToPortHosts(entry, entry.rawPortHosts);
    }
    else if (response.pluggedPorts.has_value() && (!entry.rawPortHosts.empty() || !entry.portHosts.empty()))
    {
        entry.rawPortHosts = PortHostSync::FilterPortHostsByPlugged(entry.rawPortHosts, entry.pluggedPorts);
        entry.portHosts = ApplyPeerClaimsOverlayToPortHosts(entry, entry.rawPortHosts);
    }

    if (response.source && !m_handoff)
    {
        entry.currentSource = *response.source;
        if (entry.pendingLocalSwitchTarget.has_value() && *entry.pendingLocalSwitchTarget == *response.source)
        {
            entry.pendingLocalSwitchTarget.reset();
            entry.pendingLocalSwitchExpiresAt = {};
        }
    }
    if (response.backlight && !(isActive && m_draggingBacklight) && now >= entry.backlightHoldUntil)
    {
        entry.lastKnownBacklight = *response.backlight;
        entry.backlight = *response.backlight;
        ReconcileScreenOff(entry, *response.backlight);
    }
    if (response.pictureMode && now >= entry.pictureHoldUntil)
    {
        ApplyPictureRaw(entry, *response.pictureMode);
    }
    if (response.localDimming && now >= entry.dimmingHoldUntil)
    {
        entry.localDimming = *response.localDimming;
    }
    if (response.volumeMax)
    {
        entry.volumeMax = *response.volumeMax;
    }
    bool volumeBusy = (isActive && m_draggingVolume) || entry.bleVolumeInFlight || entry.pendingBleVolume.has_value();
    if (!volumeBusy && now >= entry.volumeHoldUntil)
    {
        if (response.volume)
        {
            entry.lastKnownVolume = *response.volume;
            entry.volume = *response.volume;
        }
        if (response.muted)
        {
            entry.muted = *response.muted;
        }
    }
}

void AppState::SelectMonitor(int index)
{
    if (index < 0 || index >= static_cast<int>(m_monitors.size()))
    {
        return;
    }
    if (m_selectedIndex == index)
    {
        return;
    }
    CancelDrags();
    m_volumeAccelerator.Reset();
    m_selectedIndex = index;
    Config::SetSelectedMonitorId(m_monitors[static_cast<size_t>(index)]->profile.id);
    Notify();
}

void AppState::Refresh(bool fromTimer)
{
    if (fromTimer && m_calibrationActive)
    {
        CheckCalibrationIdleTimeout();
    }

    if (!m_initialized)
    {
        m_initialized = true;
        RefreshBuiltinBrightnessAsync();
        RefreshAudioOutputAsync();
        StartAudioOutputNotificationWatcher();
        for (auto const& entry : m_monitors)
        {
            StartEntry(entry);
        }
        ReconcileOffHostDisconnect();
        UpdateRuntimeDiagnosticSummary();
        Notify();
        return;
    }

    auto now = std::chrono::steady_clock::now();
    for (auto const& entry : m_monitors)
    {
        if (entry->isSyntheticExternal)
        {
            if (!fromTimer && entry->hasPhysicalDisplay)
            {
                ProbeDdcForEntry(entry);
            }
            continue;
        }
        bool isActive = (entry.get() == ActiveEntry());
        bool volumeBusy = (isActive && m_draggingVolume) ||
                          (entry->adbVolumeQueue && entry->adbVolumeQueue->Busy()) ||
                          entry->bleVolumeInFlight ||
                          entry->pendingBleVolume.has_value();
        if (fromTimer && volumeBusy)
        {
            continue;
        }

        if (entry->profile.HasValidBle() && m_bleManager)
        {
            if (!fromTimer)
            {
                if (entry->bleHealth.online)
                {
                    m_bleManager->Ping(entry->profile.id);
                    auto weakSelf = weak_from_this();
                    auto monId = entry->profile.id;
                    auto dispatch = m_dispatch;
                    m_bleManager->Send(monId, BleProtocol::Command::State(), [weakSelf, monId, dispatch](
                        std::optional<BleProtocol::Response> const& resp,
                        std::optional<int>) {
                        if (!resp || !resp->ok) return;
                        auto value = *resp;
                        dispatch([weakSelf, monId, value] {
                            if (auto self = weakSelf.lock())
                            {
                                self->HandleBleState(monId, value);
                            }
                        });
                    });
                }
                else
                {
                    m_bleManager->Reconnect(entry->profile.id);
                }
            }
        }

        if (entry->profile.HasValidAdb())
        {
            if (fromTimer && entry->selection.primary == BleProtocol::TransportKind::Bluetooth)
            {
                // 蓝牙当前为主通道且健康在线时，降低后台 ADB 探测至 60s 一次轻量测速，避免每 10s 拉起多个子进程
                if (entry->lastAdbProbeAt == std::chrono::steady_clock::time_point{} ||
                    (now - entry->lastAdbProbeAt) >= kStandbyAdbProbeInterval)
                {
                    ProbeAdbForEntry(entry, false);
                }
            }
            else
            {
                ProbeAdbForEntry(entry, entry->selection.primary != BleProtocol::TransportKind::Bluetooth || !fromTimer);
            }
        }

        // #06 物理已连接且 BLE 为主通道时，reconcile 恒为 Claim（节流跳过后不会再轮询 STATE）：
        // 定时器节拍内显式拉取一次 STATE，确保 HDR / 音量 / 静音 / 亮度 / 双机状态持续同步
        if (fromTimer && entry->selection.primary == BleProtocol::TransportKind::Bluetooth && entry->bleHealth.online)
        {
            RequestBleStateIfDue(entry);
        }

        // 周期刷新（10s < 45s TTL）与手动刷新：续约本机端口 OS 租约并同步远端主机（Mac/Win）端口徽标
        bool const hasInactiveOrPeerClaim =
            (FindMatchedInactiveDisplay(*entry) != nullptr)
            || !FindPeerSmartPortClaimsForEntry(*entry).empty()
            || !entry->peerClaimedPorts.empty();
        if (entry->selection.IsOnline()
            || entry->publishedPortHostLease
            || entry->lockedLocalPort.has_value()
            || hasInactiveOrPeerClaim)
        {
            bool queryWhenIdle = fromTimer || entry->blePortHostUnsupported || !entry->bleHealth.online;
            ReconcilePortHostForEntry(entry, queryWhenIdle);
        }
    }
    ReconcileOffHostDisconnect();
    if (m_hasBuiltinDisplay)
    {
        RefreshBuiltinBrightnessAsync();
    }
    RefreshAudioOutputAsync();
    if (!fromTimer)
    {
        UpdateRuntimeDiagnosticSummary();
    }
}

void AppState::ProbeAdbForEntry(std::shared_ptr<MonitorEntry> const& entry, bool fullSync)
{
    if (m_handoff) return;
    auto addressOpt = entry->profile.NormalizedAdbAddress();
    if (!addressOpt || !entry->profile.HasValidAdb())
    {
        return;
    }
    if (entry->adbPolling.exchange(true))
    {
        return;
    }

    entry->lastAdbProbeAt = std::chrono::steady_clock::now();
    std::wstring address = *addressOpt;
    uint64_t generation = entry->connectionGeneration;
    uint64_t const sourceGeneration = entry->sourceSwitchGeneration;
    uint64_t volumeRev = entry->volumeRevision;
    bool needDeploy = !entry->jarReady && fullSync;
    // #23 软熄屏期间 Settings.Global picture_backlight 仍保留熄屏前的 1..100 值：需要硬件寄存器确认才允许解除软熄屏
    bool wasScreenOff = entry->isScreenOff;
    auto self = shared_from_this();

    try
    {
        std::thread([self, entry, address, generation, sourceGeneration, volumeRev, needDeploy, fullSync, wasScreenOff] {
            bool adbFound = false;
            Adb::ProbeResult probe{};
            std::optional<int> source;
            std::optional<std::pair<int, int>> volume;
            std::optional<int> backlight;
            std::optional<int> hardwareBacklight;
            std::optional<DevicePicture::PictureModeState> pictureState;
            std::optional<BleProtocol::LocalDimmingLevel> dimming;
            bool deployed = false;

            try
            {
                adbFound = Adb::Binary().has_value();
                if (adbFound)
                {
                    probe = Adb::Probe(address);
                    if (probe.online && fullSync)
                    {
                        if (auto raw = Adb::Shell(address, L"settings get global mitv.tvplayer.hdmi.last.source"))
                        {
                            source = Util::ParseInt(*raw);
                        }
                        volume = QueryVolume(address);
                        if (needDeploy)
                        {
                            deployed = true;
                            Mtk::DeployJar(address);
                            VolDirect::DeployJar(address);
                            Mtk::DeployHpdJar(address);
                        }
                        // 背光 / 画面模式 / 精密控光均优先读 Settings.Global（零 logcat -c 污染），
                        // 仅首轮全量同步且 Settings 无效时才回退 MTK 寄存器
                        backlight = Mtk::ReadBacklight(address);
                        if (wasScreenOff)
                        {
                            hardwareBacklight = Mtk::ReadRegister(address, L"g_disp__disp_back_light");
                        }
                        pictureState = DevicePicture::ReadPictureMode(address, needDeploy);
                        dimming = DevicePicture::ReadLocalDimming(address, needDeploy);
                    }
                }
            }
            catch (...)
            {
            }

            self->Post([self, entry, generation, sourceGeneration, volumeRev, adbFound, probe, source, volume, backlight, hardwareBacklight, pictureState, dimming, deployed, fullSync] {
                entry->adbPolling = false;
                if (entry->connectionGeneration != generation)
                {
                    return;
                }

                bool const wasAdbOnline = entry->adbHealth.online;
                int const prevKnownVol = entry->lastKnownVolume;
                entry->adbMissing = !adbFound;
                entry->adbHealth.configured = entry->profile.HasValidAdb();
                entry->adbHealth.online = adbFound && probe.online;
                ApplyLatencySample(
                    entry->adbSmoothedMs,
                    entry->adbHealth.latencyMs,
                    (adbFound && probe.online) ? probe.latencyMs : std::nullopt,
                    true);
                entry->adbError = (adbFound && !probe.online) ? probe.errorDetail : std::wstring{};

                if (wasAdbOnline != entry->adbHealth.online)
                {
                    std::string const devId = BleProtocol::NormalizeDeviceId(entry->profile.bleDeviceId).value_or("-");
                    std::ostringstream oss;
                    oss << "ADB state transition monitor=" << entry->profile.id
                        << " deviceId=" << devId
                        << " online=" << (wasAdbOnline ? 1 : 0) << "->" << (entry->adbHealth.online ? 1 : 0);
                    if (entry->adbHealth.online && probe.latencyMs.has_value())
                    {
                        oss << " rttMs=" << *probe.latencyMs;
                    }
                    else if (!adbFound)
                    {
                        oss << " err=adb_missing";
                    }
                    else if (!probe.errorDetail.empty())
                    {
                        std::string errUtf8 = Util::WideToUtf8(probe.errorDetail);
                        if (errUtf8.size() > 120) errUtf8.resize(120);
                        oss << " err=" << errUtf8;
                    }
                    MiDisplay::AppLogger::Shared().Info(oss.str(), MiDisplay::LogCategory::Adb);
                }

                if (!entry->adbHealth.online && entry->adbVolumeQueue)
                {
                    entry->adbVolumeQueue->Cancel();
                }

                self->RecomputeRouting(*entry);

                if (probe.online)
                {
                    if (deployed)
                    {
                        entry->jarReady = true;
                    }
                    // 仅当 ADB 是当前主通道或当前尚无状态时回写 UI，避免覆盖低延迟蓝牙刚写入的新值
                    bool shouldApplyState =
                        entry->selection.primary == BleProtocol::TransportKind::Adb ||
                        !entry->currentSource.has_value();
                    if (fullSync && shouldApplyState)
                    {
                        auto now = std::chrono::steady_clock::now();
                        bool isActive = (self->ActiveEntry() == entry.get());
                        if (source && entry->sourceSwitchGeneration == sourceGeneration)
                        {
                            entry->currentSource = source;
                        }
                        // 软熄屏中：仅当硬件背光寄存器确已 > 0（被遥控器 / OSD 调亮）才解除；
                        // 寄存器仍为 0 或不可读时保持 backlight = 0 且不触碰软熄屏 / Gamma 遮罩
                        bool keepScreenOff = backlight && entry->isScreenOff &&
                                             !(hardwareBacklight && *hardwareBacklight > 0);
                        if (keepScreenOff)
                        {
                            entry->backlight = 0;
                        }
                        else if (backlight && !(isActive && self->m_draggingBacklight) && now >= entry->backlightHoldUntil)
                        {
                            entry->backlight = *backlight;
                            entry->lastKnownBacklight = *backlight;
                            self->ReconcileScreenOff(*entry, *backlight);
                        }
                        if (volume)
                        {
                            entry->volumeMax = volume->second > 0 ? volume->second : 100;
                            if (volumeRev == entry->volumeRevision &&
                                !(isActive && self->m_draggingVolume) &&
                                (!entry->adbVolumeQueue || !entry->adbVolumeQueue->Busy()) &&
                                now >= entry->volumeHoldUntil)
                            {
                                if (volume->first > 0) entry->muted = false;
                                entry->volume = volume->first;
                                entry->lastKnownVolume = volume->first;
                            }
                        }
                    }

                    if (fullSync)
                    {
                        // 旧版 BLE APK 的 STATE 不含画面模式 / 控光：ADB 仅回填尚缺失的字段，绝不覆盖 BLE 刚写入的新值
                        auto now = std::chrono::steady_clock::now();
                        if (pictureState && now >= entry->pictureHoldUntil &&
                            (shouldApplyState || entry->rawPictureMode < 0))
                        {
                            ApplyPictureRaw(*entry, pictureState->rawValue);
                        }
                        if (dimming && now >= entry->dimmingHoldUntil &&
                            (shouldApplyState || entry->localDimming < 0))
                        {
                            entry->localDimming = static_cast<int>(*dimming);
                        }
                        if (!entry->bleHealth.online || entry->blePortHostUnsupported)
                        {
                            self->ReconcilePortHostForEntry(entry, true);
                        }
                    }
                }

                self->ReconcileOffHostDisconnect();
                if (entry->hasPhysicalDisplay
                    && (wasAdbOnline != entry->adbHealth.online || (prevKnownVol < 0 && entry->lastKnownVolume >= 0)))
                {
                    self->SyncAudioMixerRoutingAndHardware();
                    self->SendAudioCatalogSyncToPeer();
                }
                self->Notify();
            });
        }).detach();
    }
    catch (...)
    {
        entry->adbPolling = false;
    }
}

void AppState::DeviceChanged()
{
    CancelDrags();
    m_volumeAccelerator.Reset();

    // #27 增量 diff：复用 ReloadProfiles 逻辑——仅当某台显示器的 BLE / ADB 开关、地址、deviceId 或 token 真正变化时
    // 才重启其传输会话；纯改名 / linkedDisplayKey 调整仅原地更新 profile 并重新发布快照，绝不打断现有 BLE 连接。
    bool wasInitialized = m_initialized;
    ReloadProfiles();
    if (!wasInitialized)
    {
        // 首次初始化前 ReloadProfiles 不会启动会话：此处统一按最新配置启动
        m_initialized = true;
        for (auto const& entry : m_monitors)
        {
            StartEntry(entry);
        }
        ReconcileOffHostDisconnect();
        UpdateRuntimeDiagnosticSummary();
    }
    Notify();
}

void AppState::HandleSystemWake()
{
    uint64_t const nowMs = MonotonicNowMs();
    m_systemSuspended = false;
    m_wakeUnplugGraceUntilMs = std::max(
        m_wakeUnplugGraceUntilMs,
        nowMs + PeerProtocol::kWakeTopologyFreezeMs);
    m_suppressOsLayoutPushUntilMs = std::max(
        m_suppressOsLayoutPushUntilMs,
        nowMs + PeerProtocol::kWakeTopologyFreezeMs);
    MiDisplay::AppLogger::Shared().Info(
        "[TOPO] wake_freeze_armed_ms=8000",
        MiDisplay::LogCategory::Topology);

    if (!m_initialized) return;

    // 睡眠唤醒：打破全部非 Ready BLE 会话的 15s 指数退避，立即重新扫描 / 直连；同时失效旧 DDC 句柄
    if (m_bleManager)
    {
        m_bleManager->ReconnectAll();
    }
    if (m_ddcManager)
    {
        m_ddcManager->InvalidateTopology();
    }
    if (m_audioEngine)
    {
        m_audioEngine->NotifySystemWake();
    }
    // 唤醒后显示器拓扑可能已变化（热插拔 / 分辨率 / 绑定），随后全量刷新各显示器通道与状态
    RefreshPhysicalDisplays();
    Refresh(false);
}

void AppState::SwitchDdcInput(DdcProtocol::DdcInputPortSpec spec)
{
    SwitchDdcInputForEntry(ActiveEntryShared(), spec);
}

void AppState::SwitchDdcInputForEntry(
    std::shared_ptr<MonitorEntry> const& entry,
    DdcProtocol::DdcInputPortSpec spec,
    DdcMonitor::WriteCallback onComplete)
{
    if (!spec.IsValid()
        || !entry
        || entry->backendKind != SystemDisplay::DisplayBackendKind::Ddc
        || !entry->hasPhysicalDisplay
        || entry->gdiDeviceName.empty())
    {
        if (onComplete)
        {
            auto cb = std::make_shared<DdcMonitor::WriteCallback>(std::move(onComplete));
            auto weakSelf = weak_from_this();
            Post([weakSelf, cb, spec]() {
                if (auto self = weakSelf.lock(); self && cb && *cb)
                {
                    (*cb)(false, spec.vcpOpcode, static_cast<uint32_t>(spec.value));
                }
            });
        }
        return;
    }

    ClearScreenOffForExternalWake(*entry);
    ArmSwitchOsLayoutSuppression(6000ULL);
    EnsureDdcManager();
    std::wstring key = entry->physicalDisplayKey;
    std::wstring gdi = entry->gdiDeviceName;
    std::wstring edidWide = SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(key);
    std::string pnpId = Util::WideToUtf8(edidWide);
    uint32_t serialNum = 0;
    if (auto const* d = FindCachedDisplay(key)) serialNum = d->edidSerialNumber;

    uint64_t const switchGen = ++entry->sourceSwitchGeneration;
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    auto cb = onComplete
        ? std::make_shared<DdcMonitor::WriteCallback>(std::move(onComplete))
        : std::shared_ptr<DdcMonitor::WriteCallback>{};
    m_ddcManager->SetInputSourceSpecAsync(key, gdi, spec,
        [weakSelf, dispatch, entry, pnpId, serialNum, spec, switchGen, cb](
            bool ok, uint8_t vcpCode, uint32_t rawValue) {
            if (!dispatch) return;
            dispatch([weakSelf, entry, pnpId, serialNum, spec, switchGen, cb, ok, vcpCode, rawValue]() {
                if (auto self = weakSelf.lock())
                {
                    if (entry->sourceSwitchGeneration != switchGen) return;
                    if (ok)
                    {
                        self->MaybeNotifySoftKvmAfterSwitchAway(
                            *entry,
                            static_cast<int>(spec.value),
                            /*isDdcSwitch=*/true);
                    }
                    else if ((!cb || !(*cb))
                        && spec.vcpOpcode == DdcProtocol::kVcpInputSource
                        && spec.value <= 0xFFu)
                    {
                        // 本地 DXVA2 写入失败时，若对端协同通道在线则自动通过 DdcRelayRequest 中继切源
                        self->SendDdcRelayToPeer(pnpId, serialNum, "", static_cast<uint8_t>(spec.value));
                    }
                    if (cb && *cb)
                    {
                        (*cb)(ok, vcpCode, rawValue);
                    }
                }
            });
        });

    std::wstring portLabel;
    for (auto const& port : entry->ddcResolvedInputs)
    {
        if (port.code == spec.value && port.vcpOpcode == spec.vcpOpcode)
        {
            portLabel = port.label;
            break;
        }
    }
    if (portLabel.empty())
    {
        std::wstring edid = SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(key);
        portLabel = DdcProtocol::StandardMccsInputLabel(spec, edid);
    }

    std::optional<SystemDisplay::DisplayInfo> dispOpt;
    if (auto const* d = FindCachedDisplay(key)) dispOpt = *d;
    PublishInputSwitchHud(entry, EntryName(*entry) + L" → " + portLabel, L"单向切换", dispOpt);
}

void AppState::SwitchAllDisplaysInput(int encodedParam)
{
    uint8_t const opcode = TrayProtocol::DecodeDdcInputCommandOpcode(encodedParam);
    uint16_t const code = TrayProtocol::DecodeDdcInputCommandCode(encodedParam);

    // 将智能源 ID (29/23/24/30) 与标准 MCCS VCP 0x60 码 (0x0F/0x11/0x12/0x1B) 双向映射
    std::optional<int> smartSourceId;
    std::optional<DdcProtocol::DdcInputPortSpec> ddcSpec;
    if (opcode == DdcProtocol::kVcpInputSource)
    {
        switch (code)
        {
        case 29: smartSourceId = 29; ddcSpec = DdcProtocol::DdcInputPortSpec::Standard(0x0Fu); break;
        case 23: smartSourceId = 23; ddcSpec = DdcProtocol::DdcInputPortSpec::Standard(0x11u); break;
        case 24: smartSourceId = 24; ddcSpec = DdcProtocol::DdcInputPortSpec::Standard(0x12u); break;
        case 30: smartSourceId = 30; ddcSpec = DdcProtocol::DdcInputPortSpec::Standard(0x1Bu); break;
        case 0x0Fu: smartSourceId = 29; ddcSpec = DdcProtocol::DdcInputPortSpec::Standard(0x0Fu); break;
        case 0x11u: smartSourceId = 23; ddcSpec = DdcProtocol::DdcInputPortSpec::Standard(0x11u); break;
        case 0x12u: smartSourceId = 24; ddcSpec = DdcProtocol::DdcInputPortSpec::Standard(0x12u); break;
        case 0x1Bu: smartSourceId = 30; ddcSpec = DdcProtocol::DdcInputPortSpec::Standard(0x1Bu); break;
        default:
            if (DdcProtocol::IsValidInputPortValue(code))
            {
                ddcSpec = DdcProtocol::DdcInputPortSpec::Standard(code);
            }
            break;
        }
    }
    else if (DdcProtocol::IsValidInputPortValue(code))
    {
        ddcSpec = DdcProtocol::DdcInputPortSpec::Proprietary(opcode, code);
    }

    if (m_handoff) return;
    int switchedCount = 0;
    std::shared_ptr<MonitorEntry> firstEntry;
    for (auto const& entry : m_monitors)
    {
        if (entry->backendKind == SystemDisplay::DisplayBackendKind::Smart)
        {
            if (smartSourceId.has_value()
                && entry->selection.primary
                && BleProtocol::IsSourceSupportedByMask(*smartSourceId, entry->supportedInputsMask))
            {
                SwitchSourceForEntry(entry, *smartSourceId);
                if (!firstEntry) firstEntry = entry;
                ++switchedCount;
            }
        }
        else if (entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc
            && entry->hasPhysicalDisplay && entry->ddcInputSupported && !entry->gdiDeviceName.empty()
            && ddcSpec.has_value() && ddcSpec->IsValid())
        {
            ClearScreenOffForExternalWake(*entry);
            EnsureDdcManager();
            m_ddcManager->SetInputSourceSpecAsync(entry->physicalDisplayKey, entry->gdiDeviceName, *ddcSpec, {});
            if (!firstEntry) firstEntry = entry;
            ++switchedCount;
        }
    }

    if (switchedCount > 0 && firstEntry)
    {
        std::wstring label = smartSourceId.has_value()
            ? SourceName(*smartSourceId)
            : (ddcSpec.has_value() ? DdcProtocol::StandardMccsInputLabel(*ddcSpec) : L"输入源");
        PublishInputSwitchHud(
            firstEntry,
            L"全屏同步切源 → " + label + L" · " + std::to_wstring(switchedCount) + L" 块屏",
            label,
            std::nullopt);
    }
}

void AppState::ReprobeDdc(int monitorIndex)
{
    if (m_ddcManager)
    {
        m_ddcManager->InvalidateTopology();
    }
    if (monitorIndex >= 0 && monitorIndex < static_cast<int>(m_monitors.size()))
    {
        auto const& entry = m_monitors[static_cast<size_t>(monitorIndex)];
        if (entry->isSyntheticExternal && entry->hasPhysicalDisplay)
        {
            ProbeDdcForEntry(entry);
        }
        return;
    }
    for (auto const& entry : m_monitors)
    {
        if (entry->isSyntheticExternal && entry->hasPhysicalDisplay)
        {
            ProbeDdcForEntry(entry);
        }
    }
}

void AppState::ReloadExternalDisplayPrefs()
{
    m_forceAlphaOverlayKeys = Config::LoadForceAlphaOverlaySet();
    m_manualDiagonalInchesByKey = Config::LoadManualDiagonalInchesMap();
    bool changed = false;
    for (auto const& entry : m_monitors)
    {
        if (!entry->isSyntheticExternal || entry->physicalDisplayKey.empty()) continue;
        std::wstring edid = SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(entry->physicalDisplayKey);
        auto updatedPref = Config::LoadExternalDisplayPref(entry->physicalDisplayKey, edid);
        entry->extPref = std::move(updatedPref);

        auto prevTier = entry->controlTier;
        RecomputeEntryControlTier(*entry);

        if (prevTier != SystemDisplay::DisplayControlTier::Tier2Ddc
            && entry->controlTier == SystemDisplay::DisplayControlTier::Tier2Ddc
            && !entry->isScreenOff && !entry->gdiDeviceName.empty())
        {
            SystemDisplay::GammaBlanker::Instance().Restore(entry->gdiDeviceName);
            AlphaDimmingOverlay::OverlayManager::Instance().Restore(entry->gdiDeviceName);
            entry->backlight = entry->ddcBrightness.cachedPercent;
            entry->lastKnownBacklight = entry->ddcBrightness.cachedPercent;
        }
        else if (entry->controlTier == SystemDisplay::DisplayControlTier::Tier4AlphaOverlay
            && !entry->isScreenOff && !entry->gdiDeviceName.empty())
        {
            int curAlphaB = AlphaDimmingOverlay::OverlayManager::Instance().CurrentBrightness(entry->gdiDeviceName);
            entry->backlight = curAlphaB;
            entry->lastKnownBacklight = curAlphaB;
        }
        else if (prevTier == SystemDisplay::DisplayControlTier::Tier2Ddc
            && entry->controlTier == SystemDisplay::DisplayControlTier::Tier3SoftwareGamma
            && !entry->isScreenOff && !entry->gdiDeviceName.empty())
        {
            int curGamma = SystemDisplay::GammaBlanker::Instance().CurrentBrightness(entry->gdiDeviceName);
            entry->backlight = curGamma;
            entry->lastKnownBacklight = curGamma;
        }

        RefreshDdcResolvedInputs(*entry);
        changed = true;
    }
    UpdateLocalSeamWarpTopology();
    SyncLocalSeamWarpMouseHook();
    if (changed)
    {
        SendPeerTopologyIfConnected();
        Notify();
    }
}

void AppState::SwitchSource(int sourceId)
{
    if (m_handoff) return;
    if (m_syncInputSwitch && m_monitors.size() >= 2)
    {
        // 多屏同步切源：并发对所有在线显示器执行（每台显示器各自走自己的主通道，互不阻塞）
        int dispatched = 0;
        for (auto const& entry : m_monitors)
        {
            if (entry->selection.primary)
            {
                SwitchSourceForEntry(entry, sourceId);
                ++dispatched;
            }
        }
        if (dispatched > 0) return;
    }

    auto* raw = ActiveEntry();
    if (!raw || !raw->selection.primary) return;

    for (auto const& entry : m_monitors)
    {
        if (entry.get() == raw)
        {
            SwitchSourceForEntry(entry, sourceId);
            break;
        }
    }
}

void AppState::SwitchSourceForEntry(
    std::shared_ptr<MonitorEntry> const& entry,
    int sourceId,
    bool syncPhysicalTopology,
    SourceSwitchCallback onComplete)
{
    if (m_handoff || !entry->selection.primary)
    {
        if (onComplete) onComplete(false, 0);
        return;
    }
    ClearScreenOffForExternalWake(*entry);
    ArmSwitchOsLayoutSuppression(6000ULL);
    if (entry->currentSource.has_value()
        && BleProtocol::IsValidSourceId(*entry->currentSource)
        && *entry->currentSource != sourceId)
    {
        entry->lastVerifiedReturnInput = *entry->currentSource;
    }
    uint64_t const switchGen = ++entry->sourceSwitchGeneration;
    entry->pendingLocalSwitchTarget = sourceId;
    entry->pendingLocalSwitchExpiresAt = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    MiDisplay::AppLogger::Shared().Info(
        "SwitchSource start monitor=" + entry->profile.id
            + " target=" + std::to_string(sourceId)
            + " via=" + (*entry->selection.primary == BleProtocol::TransportKind::Bluetooth ? "ble" : "adb")
            + " lockedPort=" + FormatOptInt(entry->lockedLocalPort)
            + " pinnedPort=" + FormatOptInt(entry->pinnedLocalPort)
            + " softDisc=" + (entry->isAutoSoftDisconnected ? "1" : "0"),
        MiDisplay::LogCategory::Input);
    // 0ms 即时重连 / 预启动 900ms 断开防抖：若目标即为本机端口，立刻在切源指令发出的同一毫秒恢复 Windows 显示拓扑
    ReconcileOffHostDisconnect();

    if (*entry->selection.primary == BleProtocol::TransportKind::Bluetooth && m_bleManager)
    {
        uint64_t generation = entry->connectionGeneration;
        auto weakSelf = weak_from_this();
        auto dispatch = m_dispatch;
        auto sharedCb = onComplete
            ? std::make_shared<SourceSwitchCallback>(std::move(onComplete))
            : std::shared_ptr<SourceSwitchCallback>{};
        m_bleManager->Send(entry->profile.id, BleProtocol::Command::Source(sourceId),
            [weakSelf, entry, generation, sourceId, switchGen, dispatch, syncPhysicalTopology, sharedCb](
                std::optional<BleProtocol::Response> const& resp,
                std::optional<int>) {
                bool hasResp = resp.has_value();
                BleProtocol::Response value = resp.value_or(BleProtocol::Response{});
                dispatch([weakSelf, entry, generation, sourceId, switchGen, hasResp, value, syncPhysicalTopology, sharedCb] {
                    auto self = weakSelf.lock();
                    if (!self || entry->connectionGeneration != generation)
                    {
                        if (sharedCb && *sharedCb) (*sharedCb)(false, 0);
                        return;
                    }
                    // 已有更新一次切源请求：丢弃过期回调，避免回滚 currentSource 或触发陈旧 ADB 切源
                    if (entry->sourceSwitchGeneration != switchGen)
                    {
                        if (sharedCb && *sharedCb) (*sharedCb)(false, 0);
                        return;
                    }
                    if (hasResp)
                    {
                        if (value.ok)
                        {
                            entry->bleError.clear();
                            int const confirmed = value.source.value_or(sourceId);
                            entry->currentSource = confirmed;
                            entry->pendingLocalSwitchTarget.reset();
                            entry->pendingLocalSwitchExpiresAt = {};
                            MiDisplay::AppLogger::Shared().Info(
                                "SwitchSource BLE ok monitor=" + entry->profile.id
                                    + " target=" + std::to_string(sourceId)
                                    + " actual=" + FormatOptInt(entry->currentSource),
                                MiDisplay::LogCategory::Input);
                            self->ArmSwitchOsLayoutSuppression(6000ULL);
                            self->SchedulePostSwitchPortHostReconcile(entry);
                            self->ReconcileOffHostDisconnect();
                            if (syncPhysicalTopology)
                            {
                                self->SyncPhysicalTopologyAfterSmartSwitch(*entry, confirmed);
                            }
                            self->MaybeNotifySoftKvmAfterSwitchAway(
                                *entry,
                                confirmed,
                                /*isDdcSwitch=*/false);
                            if (sharedCb && *sharedCb) (*sharedCb)(true, confirmed);
                        }
                        else if (value.err != BleProtocol::kInvalidArgumentError && entry->profile.HasValidAdb())
                        {
                            if (value.err == "not_applied")
                            {
                                self->TryBackgroundUpgradeMonitorApk(entry);
                            }
                            // BLE GATT 本身健康（音量/背光仍走低延迟蓝牙），仅切源需 ADB 执行：不降级主通道，直接 ADB 兜底
                            MiDisplay::AppLogger::Shared().Warn(
                                "BLE SOURCE returned err=" + value.err.value_or(std::string{}) + ", falling back to Wireless ADB",
                                MiDisplay::LogCategory::Input);
                            entry->bleError.clear();
                            self->SwitchSourceViaAdb(
                                entry, sourceId, false, switchGen, syncPhysicalTopology,
                                sharedCb ? *sharedCb : SourceSwitchCallback{});
                            return;
                        }
                        else
                        {
                            MiDisplay::AppLogger::Shared().Info(
                                "SwitchSource BLE failed monitor=" + entry->profile.id
                                    + " target=" + std::to_string(sourceId)
                                    + " err=" + value.err.value_or(std::string("rejected")),
                                MiDisplay::LogCategory::Input);
                            entry->bleError = L"显示器未应用蓝牙切源指令";
                            entry->pendingLocalSwitchTarget.reset();
                            entry->pendingLocalSwitchExpiresAt = {};
                            self->ReconcileOffHostDisconnect();
                            if (sharedCb && *sharedCb) (*sharedCb)(false, 0);
                        }
                        self->Notify();
                    }
                    else if (entry->adbHealth.online || entry->profile.HasValidAdb())
                    {
                        MiDisplay::AppLogger::Shared().Info(
                            "SwitchSource BLE timeout monitor=" + entry->profile.id
                                + " target=" + std::to_string(sourceId) + " fallback=adb",
                            MiDisplay::LogCategory::Input);
                        // 蓝牙主通道失败，即时故障转移到在线 ADB 热备通道
                        self->MarkPrimaryFailed(*entry, BleProtocol::TransportKind::Bluetooth);
                        self->SwitchSourceViaAdb(
                            entry, sourceId, false, switchGen, syncPhysicalTopology,
                            sharedCb ? *sharedCb : SourceSwitchCallback{});
                    }
                    else
                    {
                        MiDisplay::AppLogger::Shared().Info(
                            "SwitchSource BLE timeout monitor=" + entry->profile.id
                                + " target=" + std::to_string(sourceId) + " fallback=none",
                            MiDisplay::LogCategory::Input);
                        entry->pendingLocalSwitchTarget.reset();
                        entry->pendingLocalSwitchExpiresAt = {};
                        self->MarkPrimaryFailed(*entry, BleProtocol::TransportKind::Bluetooth);
                        self->ReconcileOffHostDisconnect();
                        if (sharedCb && *sharedCb) (*sharedCb)(false, 0);
                    }
                });
            });
    }
    else
    {
        SwitchSourceViaAdb(
            entry, sourceId, entry->bleHealth.online, switchGen,
            syncPhysicalTopology, std::move(onComplete));
    }
}

void AppState::SwitchSourceViaAdb(
    std::shared_ptr<MonitorEntry> const& entry,
    int sourceId,
    bool allowBleFallback,
    uint64_t switchGen,
    bool syncPhysicalTopology,
    SourceSwitchCallback onComplete)
{
    auto addressOpt = entry->profile.NormalizedAdbAddress();
    if (!addressOpt)
    {
        if (entry->sourceSwitchGeneration == switchGen)
        {
            entry->pendingLocalSwitchTarget.reset();
            entry->pendingLocalSwitchExpiresAt = {};
            ReconcileOffHostDisconnect();
        }
        if (onComplete) onComplete(false, 0);
        return;
    }
    std::wstring address = *addressOpt;
    ArmSwitchOsLayoutSuppression(6000ULL);
    uint64_t generation = entry->connectionGeneration;
    auto self = shared_from_this();
    auto sharedCb = onComplete
        ? std::make_shared<SourceSwitchCallback>(std::move(onComplete))
        : std::shared_ptr<SourceSwitchCallback>{};

    try
    {
        std::thread([self, entry, address, generation, sourceId, allowBleFallback, switchGen, syncPhysicalTopology, sharedCb] {
            try
            {
                auto probe = Adb::Probe(address);
                if (!probe.online)
                {
                    self->Post([self, entry, generation, sourceId, allowBleFallback, switchGen, syncPhysicalTopology, sharedCb] {
                        if (entry->connectionGeneration != generation)
                        {
                            if (sharedCb && *sharedCb) (*sharedCb)(false, 0);
                            return;
                        }
                        MiDisplay::AppLogger::Shared().Info(
                            "SwitchSource ADB offline monitor=" + entry->profile.id
                                + " target=" + std::to_string(sourceId),
                            MiDisplay::LogCategory::Input);
                        self->MarkPrimaryFailed(*entry, BleProtocol::TransportKind::Adb);
                        if (allowBleFallback && entry->bleHealth.online
                            && entry->sourceSwitchGeneration == switchGen)
                        {
                            self->SwitchSourceForEntry(
                                entry, sourceId, syncPhysicalTopology,
                                sharedCb ? *sharedCb : SourceSwitchCallback{});
                        }
                        else
                        {
                            if (entry->sourceSwitchGeneration == switchGen)
                            {
                                entry->pendingLocalSwitchTarget.reset();
                                entry->pendingLocalSwitchExpiresAt = {};
                                self->ReconcileOffHostDisconnect();
                            }
                            if (sharedCb && *sharedCb) (*sharedCb)(false, 0);
                        }
                    });
                    return;
                }

                auto prevRaw = Adb::Shell(address, L"settings get global mitv.tvplayer.hdmi.last.source", 1500);
                auto prevParsed = prevRaw ? Util::ParseInt(*prevRaw) : std::nullopt;
                if (!prevParsed || *prevParsed != sourceId)
                {
                    Adb::Shell(address, L"am force-stop com.xiaomi.mitv.tvplayer");
                }
                auto startOut = Adb::Shell(address,
                    std::wstring(L"am start -a com.xiaomi.mitv.tvplayer.EXTSRC_PLAY "
                                 L"-n com.xiaomi.mitv.tvplayer/.ExternalSourceActivity "
                                 L"--ei input ") +
                    std::to_wstring(sourceId) + L" -f 0x10000000");
                bool const startOk = startOut.has_value();
                std::this_thread::sleep_for(std::chrono::milliseconds(900));

                auto raw = Adb::Shell(address, L"settings get global mitv.tvplayer.hdmi.last.source");
                auto parsed = raw ? Util::ParseInt(*raw) : std::nullopt;
                self->Post([self, entry, generation, probe, parsed, startOk, sourceId, switchGen, syncPhysicalTopology, sharedCb] {
                    if (entry->connectionGeneration != generation)
                    {
                        if (sharedCb && *sharedCb) (*sharedCb)(false, 0);
                        return;
                    }
                    ApplyLatencySample(entry->adbSmoothedMs, entry->adbHealth.latencyMs, probe.latencyMs);
                    bool const succeeded = startOk || (parsed && *parsed == sourceId);
                    int const confirmed = parsed.value_or(sourceId);
                    // 仅最新一次切源请求可覆盖 currentSource 并安排端口重对账
                    if (entry->sourceSwitchGeneration == switchGen)
                    {
                        if (succeeded)
                        {
                            entry->currentSource = confirmed;
                        }
                        entry->pendingLocalSwitchTarget.reset();
                        entry->pendingLocalSwitchExpiresAt = {};
                        MiDisplay::AppLogger::Shared().Info(
                            std::string(succeeded ? "SwitchSource ADB ok monitor=" : "SwitchSource ADB failed monitor=")
                                + entry->profile.id
                                + " target=" + std::to_string(sourceId)
                                + " actual=" + FormatOptInt(entry->currentSource),
                            MiDisplay::LogCategory::Input);
                    }
                    self->RecomputeRouting(*entry);
                    if (entry->sourceSwitchGeneration == switchGen)
                    {
                        if (succeeded)
                        {
                            self->ArmSwitchOsLayoutSuppression(6000ULL);
                        }
                        self->SchedulePostSwitchPortHostReconcile(entry);
                        self->ReconcileOffHostDisconnect();
                        if (succeeded && syncPhysicalTopology)
                        {
                            self->SyncPhysicalTopologyAfterSmartSwitch(*entry, confirmed);
                        }
                        if (succeeded)
                        {
                            self->MaybeNotifySoftKvmAfterSwitchAway(
                                *entry,
                                confirmed,
                                /*isDdcSwitch=*/false);
                        }
                        if (sharedCb && *sharedCb) (*sharedCb)(succeeded, succeeded ? confirmed : 0);
                    }
                    else if (sharedCb && *sharedCb)
                    {
                        (*sharedCb)(false, 0);
                    }
                    self->Notify();
                });
            }
            catch (...)
            {
                self->Post([self, entry, generation, switchGen, sharedCb] {
                    if (entry->connectionGeneration != generation)
                    {
                        if (sharedCb && *sharedCb) (*sharedCb)(false, 0);
                        return;
                    }
                    if (entry->sourceSwitchGeneration == switchGen)
                    {
                        entry->pendingLocalSwitchTarget.reset();
                        entry->pendingLocalSwitchExpiresAt = {};
                        self->ReconcileOffHostDisconnect();
                    }
                    if (sharedCb && *sharedCb) (*sharedCb)(false, 0);
                });
            }
        }).detach();
    }
    catch (...)
    {
        if (entry->sourceSwitchGeneration == switchGen)
        {
            entry->pendingLocalSwitchTarget.reset();
            entry->pendingLocalSwitchExpiresAt = {};
            ReconcileOffHostDisconnect();
        }
        if (sharedCb && *sharedCb) (*sharedCb)(false, 0);
    }
}

void AppState::BeginVolumeDrag()
{
    m_draggingVolume = true;
    if (auto* entry = ActiveEntry())
    {
        ++entry->volumeRevision;
        if (entry->adbVolumeQueue) entry->adbVolumeQueue->Cancel();
        entry->pendingBleVolume.reset();
        ++entry->bleDebounceToken;
        entry->volumeHoldUntil = std::chrono::steady_clock::time_point::max();
    }
}

void AppState::SetVolume(int target)
{
    // 拖动期间前端每 ~80ms 发送一次 SetVolume，松手再发送最终值：每次都立即把目标值推入异步同步队列并刷新保持窗口，
    // 旧轮询快照不会回弹覆盖，且仅入队 / 起防抖线程，不阻塞托盘消息泵。
    m_draggingVolume = false;
    m_volumeAccelerator.Reset();
    std::chrono::milliseconds debounce{};
    if (auto* entry = ActiveEntry())
    {
        entry->volumeHoldUntil = std::chrono::steady_clock::now() + kVolumeHoldAfterRelease;
        // ADB 通道经子进程直写，拖动期间用短防抖尾次合并；BLE 通道由「单飞 + 最新值覆盖」天然合并
        if (entry->selection.primary == BleProtocol::TransportKind::Adb)
        {
            debounce = kSliderDragDebounce;
        }
    }
    ApplyVolume(target, debounce);
}

std::string AppState::ResolveVolumeKeyTargetHostId() const
{
    if (m_softKvm
        && m_softKvm->CurrentState() == SoftKvm::KvmState::PooledRemoteFocus
        && m_peerState.controlConnected
        && !m_peerState.peerHostId.empty())
    {
        return m_peerState.peerHostId;
    }
    return LocalAudioHostId();
}

void AppState::HandleRemoteVolumeKeyFromSoftKvm(uint32_t vk, bool isRepeat, bool isRemoteFocus)
{
    auto const keyOpt = RemoteVolumeKeyTracker::VkToVolumeKey(vk);
    if (!keyOpt.has_value())
    {
        return;
    }
    std::string targetHostId = LocalAudioHostId();
    if (isRemoteFocus
        && m_peerState.controlConnected
        && !m_peerState.peerHostId.empty())
    {
        targetHostId = m_peerState.peerHostId;
    }
    HandleVolumeKeyForTargetHost(VolumeKeyAction{ *keyOpt, isRepeat }, targetHostId);
}

void AppState::HandleVolumeKey(VolumeKeyAction action)
{
    HandleVolumeKeyForTargetHost(action, ResolveVolumeKeyTargetHostId());
}

void AppState::HandleVolumeKeyForTargetHost(VolumeKeyAction action, std::string const& targetHostId)
{
    // Phase 5 / Mission 3 统一键盘音量键：严格绑定光标归属目标主机，步进其有效路由输出并单通道下发 0x44
    auto const catalog = BuildCombinedAudioCatalog();
    std::string const localHostId = LocalAudioHostId();
    std::string const effectiveTargetHostId = targetHostId.empty() ? localHostId : targetHostId;
    bool const isRemoteTarget = !effectiveTargetHostId.empty() && effectiveTargetHostId != localHostId;
    bool const audioMixerReady = m_audioEngine
        && (m_audioEngine->IsRunning() || !catalog.empty() || isRemoteTarget);

    if (audioMixerReady)
    {
        std::string actionStr;
        int deltaPct = 0;
        if (action.key == VolumeKey::Mute)
        {
            m_volumeAccelerator.Reset();
            actionStr = "mute";
        }
        else
        {
            int const direction = (action.key == VolumeKey::Up) ? 1 : -1;
            double const now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            auto const step = m_volumeAccelerator.Next(direction, action.repeat, now);
            if (!step) return;
            actionStr = (direction > 0) ? "up" : "down";
            // VolumeStepAccelerator::Next 返回 {1, 2, 5}，乘 2 对齐 0..100% 音频步进 {2, 4, 10}%
            deltaPct = (*step) * 2;
        }

        auto const onlineHostIds = OnlineAudioHostIds();
        auto const resolvedTopo = BuildResolvedPhysicalTopology();
        auto const topoProj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(catalog, resolvedTopo);
        AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            m_audioState,
            catalog,
            onlineHostIds,
            actionStr,
            deltaPct,
            NextAudioStamp(),
            effectiveTargetHostId,
            &topoProj);
        SyncAudioMixerRoutingAndHardware();

        if (m_peerLink && m_peerState.controlConnected)
        {
            AudioMixer::AudioGlobalVolumeStepPacket pkt{};
            pkt.senderHostId = localHostId;
            pkt.action = actionStr;
            pkt.deltaPct = deltaPct;
            pkt.eventId = ++m_audioGlobalStepSeq;
            pkt.targetHostId = effectiveTargetHostId;
            m_peerLink->SendControlJson(
                PeerProtocol::PeerMessageType::AudioGlobalVolumeStep,
                AudioMixer::SerializeAudioGlobalVolumeStep(pkt));
        }

        // Sender HUD 门控：仅当目标主机为本机时在本机光标所在屏幕弹最终混音 HUD；目标为对端时绝不弹本机 HUD
        if (AudioMixer::ShouldPresentVolumeHudOnSender(effectiveTargetHostId, localHostId))
        {
            if (!PublishAudioMixerVolumeHudForTarget(effectiveTargetHostId, std::nullopt, /*forceImmediate=*/true))
            {
                Notify();
            }
        }
        else
        {
            Notify();
        }
        return;
    }

    // 兜底：若音频混合器尚未就绪，回退旧单屏路由
    auto route = ResolveTargetMonitor(m_hotkeyConfig.volumeTarget, /*liveCursor=*/!action.repeat);
    std::vector<std::shared_ptr<MonitorEntry>> targets;
    for (auto const& candidate : route.entries)
    {
        if (CanEntryCaptureVolumeKeys(*candidate))
        {
            targets.push_back(candidate);
        }
    }
    if (targets.empty()) return;

    if (action.key == VolumeKey::Mute)
    {
        m_volumeAccelerator.Reset();
        for (auto const& target : targets) ToggleMuteForEntry(target);
    }
    else
    {
        int direction = action.key == VolumeKey::Up ? 1 : -1;
        double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        auto step = m_volumeAccelerator.Next(direction, action.repeat, now);
        if (!step) return;
        for (auto const& target : targets)
        {
            int current = 0;
            if (target->backendKind == SystemDisplay::DisplayBackendKind::Ddc)
            {
                current = (target->muted && !target->ddcMute.supportsVcpMute)
                    ? target->ddcMute.restoreVolumePercent
                    : target->lastKnownVolume;
            }
            else
            {
                current = (target->muted && target->selection.primary == BleProtocol::TransportKind::Adb)
                    ? target->restoreVolume
                    : target->lastKnownVolume;
            }
            ApplyVolumeForEntry(target, current + direction * *step, std::chrono::milliseconds(350));
        }
    }
    PublishVolumeHud(targets.front(), route.display);
}

void AppState::ApplyVolume(int target, std::chrono::milliseconds debounce)
{
    if (auto entry = ActiveEntryShared())
    {
        ApplyVolumeForEntry(entry, target, debounce);
    }
}

void AppState::ApplyVolumeForEntry(std::shared_ptr<MonitorEntry> const& entry, int target, std::chrono::milliseconds debounce)
{
    if (entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc)
    {
        if (!entry->hasPhysicalDisplay || !entry->ddcVolume.supported || entry->gdiDeviceName.empty()) return;
        int predicted = std::clamp(target, 0, 100);
        DdcProtocol::ApplyVolumePercentToMuteState(entry->ddcMute, predicted);
        entry->muted = entry->ddcMute.muted;
        entry->lastKnownVolume = predicted;
        entry->volume = predicted;
        entry->volumeMax = 100.0;
        entry->ddcVolume.cachedPercent = predicted;
        entry->extPref.cachedVolume = predicted;

        // 交互拖拽（debounce <= 100ms）：领先+节流快路径（距上次下发满 90ms 或首次立即异步写入 DDC）+ 120ms 尾次对齐写盘；
        // 键盘快捷键连发（debounce > 100ms）：保持 350ms 合并行为避免高频阻塞 DDC 总线。
        int64_t const nowSteadyMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        bool const interactiveDrag = (debounce.count() <= 100);
        uint64_t const generation = entry->connectionGeneration;

        auto dispatchDdcWrite = [this, entry, generation](int volToWrite, bool persistPref) {
            EnsureDdcManager();
            auto weakInner = weak_from_this();
            auto innerDispatch = m_dispatch;
            m_ddcManager->SetVolumeAsync(entry->physicalDisplayKey, entry->gdiDeviceName,
                volToWrite, entry->ddcVolume.maxValue,
                [weakInner, entry, generation, volToWrite, innerDispatch](bool ok, uint8_t, uint32_t) {
                    innerDispatch([weakInner, entry, generation, volToWrite, ok] {
                        auto s = weakInner.lock();
                        if (!s || entry->connectionGeneration != generation) return;
                        if (ok) entry->ddcVolume.RecordWriteSuccess(volToWrite);
                        else entry->ddcVolume.RecordWriteFailure();
                    });
                });
            if (persistPref)
            {
                Config::UpsertExternalDisplayPref(entry->extPref);
            }
        };

        if (interactiveDrag && (entry->ddcLastVolumeWriteMs == 0 || (nowSteadyMs - entry->ddcLastVolumeWriteMs) >= 90))
        {
            entry->ddcLastVolumeWriteMs = nowSteadyMs;
            dispatchDdcWrite(predicted, false);
        }

        auto const effectiveDebounce = interactiveDrag
            ? std::chrono::milliseconds(120)
            : std::max(debounce, std::chrono::milliseconds(350));
        uint64_t const token = ++entry->ddcVolumeDebounceToken;
        int64_t const deadlineMs = nowSteadyMs + effectiveDebounce.count();
        entry->ddcVolumeDebounceDeadlineMs.store(deadlineMs, std::memory_order_release);

        bool expectedScheduled = false;
        if (entry->ddcVolumeDebounceActive.compare_exchange_strong(expectedScheduled, true, std::memory_order_acq_rel))
        {
            auto weakSelf = weak_from_this();
            auto dispatch = m_dispatch;
            try
            {
                std::thread([weakSelf, entry, generation, dispatch] {
                    for (;;)
                    {
                        int64_t const targetMs = entry->ddcVolumeDebounceDeadlineMs.load(std::memory_order_acquire);
                        int64_t const nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
                        if (nowMs >= targetMs) break;
                        std::this_thread::sleep_for(std::chrono::milliseconds(std::min<int64_t>(targetMs - nowMs, 30)));
                    }
                    entry->ddcVolumeDebounceActive.store(false, std::memory_order_release);
                    dispatch([weakSelf, entry, generation] {
                        auto self = weakSelf.lock();
                        if (!self || entry->connectionGeneration != generation
                            || !entry->hasPhysicalDisplay || entry->gdiDeviceName.empty())
                        {
                            return;
                        }
                        int const finalVol = std::clamp(entry->extPref.cachedVolume, 0, 100);
                        entry->ddcLastVolumeWriteMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
                        self->EnsureDdcManager();
                        auto weakInner = self->weak_from_this();
                        auto innerDispatch = self->m_dispatch;
                        self->m_ddcManager->SetVolumeAsync(entry->physicalDisplayKey, entry->gdiDeviceName,
                            finalVol, entry->ddcVolume.maxValue,
                            [weakInner, entry, generation, finalVol, innerDispatch](bool ok, uint8_t, uint32_t) {
                                innerDispatch([weakInner, entry, generation, finalVol, ok] {
                                    auto s = weakInner.lock();
                                    if (!s || entry->connectionGeneration != generation) return;
                                    if (ok) entry->ddcVolume.RecordWriteSuccess(finalVol);
                                    else entry->ddcVolume.RecordWriteFailure();
                                });
                            });
                        Config::UpsertExternalDisplayPref(entry->extPref);
                    });
                }).detach();
            }
            catch (...)
            {
                entry->ddcVolumeDebounceActive.store(false, std::memory_order_release);
                entry->ddcLastVolumeWriteMs = nowSteadyMs;
                dispatchDdcWrite(predicted, true);
            }
        }
        (void)token;

        Notify();
        return;
    }

    if (entry->backendKind != SystemDisplay::DisplayBackendKind::Smart) return;
    if (entry->lastKnownVolume < 0 || !entry->selection.primary) return;

    int maximum = std::max(1, static_cast<int>(std::lround(entry->volumeMax)));
    int predicted = std::clamp(target, 0, maximum);
    if (predicted > 0) entry->muted = false;
    entry->lastKnownVolume = predicted;
    entry->volume = predicted;
    entry->volumeHoldUntil = std::chrono::steady_clock::now() + kVolumeHoldAfterApply;

    if (*entry->selection.primary == BleProtocol::TransportKind::Bluetooth)
    {
        EnqueueBleVolume(entry, predicted, debounce);
    }
    else
    {
        EnqueueAdbVolume(entry, predicted, debounce);
    }
    Notify();
}

void AppState::EnqueueBleVolume(std::shared_ptr<MonitorEntry> const& entry, int target, std::chrono::milliseconds debounce)
{
    ++entry->volumeRevision;
    entry->pendingBleVolume = target;
    uint64_t token = ++entry->bleDebounceToken;

    if (debounce.count() <= 0)
    {
        DispatchNextBleVolume(entry);
        return;
    }

    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    uint64_t generation = entry->connectionGeneration;
    try
    {
        std::thread([weakSelf, entry, token, generation, debounce, dispatch] {
            std::this_thread::sleep_for(debounce);
            dispatch([weakSelf, entry, token, generation] {
                auto self = weakSelf.lock();
                if (!self || entry->connectionGeneration != generation || entry->bleDebounceToken != token)
                {
                    return;
                }
                self->DispatchNextBleVolume(entry);
            });
        }).detach();
    }
    catch (...)
    {
        DispatchNextBleVolume(entry);
    }
}

void AppState::DispatchNextBleVolume(std::shared_ptr<MonitorEntry> const& entry)
{
    if (entry->bleVolumeInFlight || !entry->pendingBleVolume || !m_bleManager || !entry->bleHealth.online)
    {
        return;
    }

    int target = *entry->pendingBleVolume;
    entry->pendingBleVolume.reset();
    entry->bleVolumeInFlight = true;

    bool showOsd = Config::ShowMonitorVolumeOsd().value_or(false);
    SendBleVolume(entry, entry->connectionGeneration, target, showOsd);
}

void AppState::SendBleVolume(std::shared_ptr<MonitorEntry> const& entry, uint64_t generation, int target, bool showOsd)
{
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;

    m_bleManager->Send(entry->profile.id, BleProtocol::Command::Volume(target, showOsd),
        [weakSelf, entry, generation, target, showOsd, dispatch](
            std::optional<BleProtocol::Response> const& resp,
            std::optional<int>) {
            bool hasResp = resp.has_value();
            BleProtocol::Response value = resp.value_or(BleProtocol::Response{});
            dispatch([weakSelf, entry, generation, target, showOsd, hasResp, value] {
                auto self = weakSelf.lock();
                if (!self || entry->connectionGeneration != generation) return;

                if (showOsd && hasResp && !value.ok && value.err == BleProtocol::kInvalidArgumentError && self->m_bleManager)
                {
                    // 旧版 APK 不支持带 `1` 的扩展参数（但默认就会弹出显示器 OSD），无感回退旧协议格式
                    self->SendBleVolume(entry, generation, target, false);
                    return;
                }

                entry->bleVolumeInFlight = false;

                if (hasResp)
                {
                    bool hasNewer = entry->pendingBleVolume.has_value();
                    bool isActive = (self->ActiveEntry() == entry.get());
                    if (!hasNewer && !(isActive && self->m_draggingVolume))
                    {
                        if (value.volume)
                        {
                            entry->lastKnownVolume = *value.volume;
                            entry->volume = *value.volume;
                        }
                        if (value.muted)
                        {
                            entry->muted = *value.muted;
                        }
                        entry->volumeHoldUntil = std::chrono::steady_clock::now() + kVolumeHoldAfterRelease;
                        self->Notify();
                    }
                    if (hasNewer)
                    {
                        self->DispatchNextBleVolume(entry);
                    }
                }
                else if (entry->adbHealth.online)
                {
                    // 蓝牙音量下发失败且 ADB 热备在线：自动故障转移到 ADB 队列
                    int finalTarget = entry->pendingBleVolume.value_or(target);
                    entry->pendingBleVolume.reset();
                    self->MarkPrimaryFailed(*entry, BleProtocol::TransportKind::Bluetooth);
                    self->EnqueueAdbVolume(entry, finalTarget, {});
                }
            });
        });
}

void AppState::EnqueueAdbVolume(std::shared_ptr<MonitorEntry> const& entry, int target, std::chrono::milliseconds debounce)
{
    auto addressOpt = entry->profile.NormalizedAdbAddress();
    if (!addressOpt) return;
    std::wstring address = *addressOpt;

    if (!entry->adbVolumeQueue)
    {
        auto weakSelf = weak_from_this();
        std::weak_ptr<MonitorEntry> weakEntry = entry;
        auto dispatch = m_dispatch;

        entry->adbVolumeQueue = std::make_unique<VolumeSyncQueue>(VolumeSyncBackend{
            [address](int value) { VolDirect::Set(address, value, Config::ShowMonitorVolumeOsd().value_or(false)); },
            [address]() -> std::optional<int> {
                auto result = QueryVolume(address);
                return result ? std::optional<int>(result->first) : std::nullopt;
            },
            [address](int delta) {
                if (delta == 0) return;
                std::wstring command = L"input keyevent";
                for (int i = 0; i < std::min(std::abs(delta), 200); ++i)
                    command += delta > 0 ? L" 24" : L" 25";
                Adb::Exec(address, { L"shell", command }, 15000);
            }
        }, [weakSelf, weakEntry, dispatch](uint64_t generation, std::optional<int> corrected) {
            dispatch([weakSelf, weakEntry, generation, corrected] {
                auto self = weakSelf.lock();
                auto ent = weakEntry.lock();
                if (!self || !ent || !ent->adbVolumeQueue || !ent->adbVolumeQueue->IsCurrent(generation)) return;
                if (self->ActiveEntry() == ent.get() && self->m_draggingVolume) return;
                if (corrected)
                {
                    ent->lastKnownVolume = *corrected;
                    ent->volume = *corrected;
                    if (*corrected > 0) ent->muted = false;
                }
                ent->volumeHoldUntil = std::chrono::steady_clock::now() + kVolumeHoldAfterRelease;
                self->Notify();
            });
        });
    }
    ++entry->volumeRevision;
    entry->adbVolumeQueue->Enqueue(target, debounce);
}

void AppState::BeginBacklightDrag()
{
    m_draggingBacklight = true;
    if (auto* entry = ActiveEntry())
    {
        entry->backlightHoldUntil = std::chrono::steady_clock::time_point::max();
    }
}

void AppState::SetBacklight(int target)
{
    m_draggingBacklight = false;
    auto entry = ActiveEntryShared();
    if (!entry || !IsEntryOnline(*entry)) return;
    // 拖动期间的高频 SetBacklight：SetBacklightForEntry 立即刷新 backlightHoldUntil 并以短防抖尾次合并（token 作废旧写入），
    // 旧轮询快照不会回弹覆盖；松手最终值同样走该路径落地最新目标
    SetBacklightForEntry(entry, target, false,
        entry->isSyntheticExternal ? std::chrono::milliseconds(0) : kSliderDragDebounce);
}

// force == true 用于全局热键 / 软熄屏路径：即便目标值与最近已知背光相同（例如熄屏态唤醒回同一数值）也必须落地硬件写入。
void AppState::SetBacklightForEntry(
    std::shared_ptr<MonitorEntry> const& entry,
    int target,
    bool force,
    std::chrono::milliseconds debounce)
{
    if (entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc
        || entry->backendKind == SystemDisplay::DisplayBackendKind::SoftwareGamma)
    {
        if (!entry->hasPhysicalDisplay || entry->gdiDeviceName.empty()) return;
        int predicted = std::clamp(target, 0, 100);
        if (!force && predicted == static_cast<int>(std::lround(entry->backlight)) && !entry->isScreenOff)
        {
            return;
        }
        if (predicted >= 1) entry->lastKnownBacklight = predicted;
        entry->backlight = predicted;
        if (!force)
        {
            bool wasHolding = entry->screenOff.IsHoldingForScreenOff();
            entry->screenOff.HandleExternalBacklightChanged(predicted);
            SyncScreenOffFlag(*entry);
            if (wasHolding && !entry->screenOff.IsHoldingForScreenOff() && !entry->isScreenOff)
            {
                PublishHoldHud(entry, 0, 0.0, std::nullopt);
            }
        }

        if (entry->controlTier == SystemDisplay::DisplayControlTier::Tier4AlphaOverlay)
        {
            if (!entry->isScreenOff)
            {
                AlphaDimmingOverlay::OverlayManager::Instance().SetBrightness(entry->gdiDeviceName, predicted);
            }
            entry->extPref.cachedBrightness = predicted;
            SchedulePeerTopologyBrightnessSync();
            Notify();
            return;
        }

        if (entry->backendKind == SystemDisplay::DisplayBackendKind::SoftwareGamma)
        {
            if (!entry->isScreenOff)
            {
                bool const hdrNow = SystemDisplay::IsDisplayAdvancedColorEnabled(entry->gdiDeviceName);
                bool const needAlpha = entry->forceAlphaOverlay || hdrNow;
                if (needAlpha || !SystemDisplay::GammaBlanker::Instance().SetBrightness(entry->gdiDeviceName, predicted))
                {
                    entry->hdrActive = hdrNow;
                    if (!needAlpha) entry->gammaRampFailed = true;
                    entry->controlTier = SystemDisplay::DisplayControlTier::Tier4AlphaOverlay;
                    SystemDisplay::GammaBlanker::Instance().Restore(entry->gdiDeviceName);
                    AlphaDimmingOverlay::OverlayManager::Instance().SetBrightness(entry->gdiDeviceName, predicted);
                }
            }
            entry->extPref.cachedBrightness = predicted;
            SchedulePeerTopologyBrightnessSync();
            Notify();
            return;
        }

        // Tier 2: DDC/CI 硬件亮度写入（由 per-monitor 50ms 写合并队列直接限速，绝不阻塞 UI / 钩子线程）
        entry->ddcBrightness.cachedPercent = predicted;
        entry->extPref.cachedBrightness = predicted;
        EnsureDdcManager();
        auto weakSelf = weak_from_this();
        auto dispatch = m_dispatch;
        uint64_t generation = entry->connectionGeneration;
        m_ddcManager->SetBrightnessAsync(entry->physicalDisplayKey, entry->gdiDeviceName,
            predicted, entry->ddcBrightness.maxValue,
            [weakSelf, entry, generation, predicted, dispatch](bool ok, uint8_t, uint32_t) {
                dispatch([weakSelf, entry, generation, predicted, ok] {
                    auto self = weakSelf.lock();
                    if (!self || entry->connectionGeneration != generation) return;
                    if (ok)
                    {
                        entry->ddcBrightness.RecordWriteSuccess(predicted);
                    }
                    else
                    {
                        entry->ddcBrightness.RecordWriteFailure();
                        // 若盲写模式连续失败 3 次，自动无感降级为 Tier 3 SoftwareGamma（HDR 或 Gamma 失败时自动切至 Tier 4 Alpha 遮罩）
                        if (entry->ddcBrightness.consecutiveWriteFailures >= 3
                            && entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc)
                        {
                            entry->ddcHardwareSupported = false;
                            self->RecomputeEntryControlTier(*entry);
                            if (!entry->isScreenOff && !entry->gdiDeviceName.empty())
                            {
                                if (entry->controlTier == SystemDisplay::DisplayControlTier::Tier4AlphaOverlay)
                                {
                                    AlphaDimmingOverlay::OverlayManager::Instance().SetBrightness(entry->gdiDeviceName, predicted);
                                }
                                else if (!SystemDisplay::GammaBlanker::Instance().SetBrightness(entry->gdiDeviceName, predicted))
                                {
                                    entry->gammaRampFailed = true;
                                    entry->controlTier = SystemDisplay::DisplayControlTier::Tier4AlphaOverlay;
                                    AlphaDimmingOverlay::OverlayManager::Instance().SetBrightness(entry->gdiDeviceName, predicted);
                                }
                            }
                            self->Notify();
                        }
                    }
                });
            });
        SchedulePeerTopologyBrightnessSync();
        Notify();
        return;
    }

    if (!entry->selection.primary) return;

    entry->backlightHoldUntil = std::chrono::steady_clock::now() + kBacklightHoldAfterSet;
    if (entry->lastKnownBacklight < 0) return;
    if (!force && target == entry->lastKnownBacklight && !entry->isScreenOff) return;

    // 0 为软熄屏（需新版 APK；旧版返回 invalid_argument 时自动回退 ADB）
    int predicted = std::clamp(target, 0, 100);
    if (predicted >= 1) entry->lastKnownBacklight = predicted;
    entry->backlight = predicted;
    if (!force)
    {
        // 面板滑块手动调光：同步软熄屏状态机（取消倒计时、清除 / 进入熄屏态）
        bool wasHolding = entry->screenOff.IsHoldingForScreenOff();
        entry->screenOff.HandleExternalBacklightChanged(predicted);
        SyncScreenOffFlag(*entry);
        if (wasHolding && !entry->screenOff.IsHoldingForScreenOff() && !entry->isScreenOff)
        {
            // 打断了进行中的长按倒计时：立即收起置顶倒计时 HUD，避免残留
            PublishHoldHud(entry, 0, 0.0, std::nullopt);
        }
    }
    SchedulePeerTopologyBrightnessSync();
    Notify();

    uint64_t token = ++entry->backlightWriteToken;
    if (debounce.count() <= 0)
    {
        SendBacklight(entry, predicted);
        return;
    }

    // 250ms 防抖尾次合并：连按期间只把最后一个目标值直写硬件，界面 / HUD 立即使用预测值
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    uint64_t generation = entry->connectionGeneration;
    try
    {
        std::thread([weakSelf, entry, token, generation, predicted, debounce, dispatch] {
            std::this_thread::sleep_for(debounce);
            dispatch([weakSelf, entry, token, generation, predicted] {
                auto self = weakSelf.lock();
                if (!self || entry->connectionGeneration != generation || entry->backlightWriteToken != token)
                {
                    return;
                }
                self->SendBacklight(entry, predicted);
            });
        }).detach();
    }
    catch (...)
    {
        SendBacklight(entry, predicted);
    }
}

void AppState::SendBacklight(std::shared_ptr<MonitorEntry> const& entry, int predicted)
{
    if (!entry->selection.primary) return;

    if (*entry->selection.primary == BleProtocol::TransportKind::Bluetooth && m_bleManager)
    {
        uint64_t generation = entry->connectionGeneration;
        uint64_t writeToken = entry->backlightWriteToken;
        auto weakSelf = weak_from_this();
        auto dispatch = m_dispatch;
        m_bleManager->Send(entry->profile.id, BleProtocol::Command::Backlight(predicted),
            [weakSelf, entry, generation, writeToken, predicted, dispatch](
                std::optional<BleProtocol::Response> const& resp,
                std::optional<int>) {
                bool hasResp = resp.has_value();
                BleProtocol::Response value = resp.value_or(BleProtocol::Response{});
                dispatch([weakSelf, entry, generation, writeToken, predicted, hasResp, value] {
                    auto self = weakSelf.lock();
                    if (!self || entry->connectionGeneration != generation) return;
                    // 更新的写入已在途（拖动滑块连发）：丢弃旧应答，避免回弹抖动
                    bool superseded = entry->backlightWriteToken != writeToken;
                    if (hasResp && !value.ok)
                    {
                        // 旧版 APK 对 BACKLIGHT 0 返回 invalid_argument / unknown_command：保持 BLE 在线，仅本次回退 ADB
                        if (BleProtocol::DecideBleFallback(value, entry->adbHealth, predicted == 0) ==
                            BleProtocol::BleFallbackAction::FallbackViaAdbKeepingBle)
                        {
                            entry->bleError.clear();
                            self->SetBacklightViaAdb(entry, predicted, false);
                        }
                    }
                    else if (hasResp)
                    {
                        bool isActive = (self->ActiveEntry() == entry.get());
                        if (!superseded && !(isActive && self->m_draggingBacklight) && value.backlight)
                        {
                            if (*value.backlight >= 1) entry->lastKnownBacklight = *value.backlight;
                            entry->backlight = *value.backlight;
                            self->ReconcileScreenOff(*entry, *value.backlight);
                            self->Notify();
                        }
                    }
                    else if (entry->adbHealth.online)
                    {
                        self->MarkPrimaryFailed(*entry, BleProtocol::TransportKind::Bluetooth);
                        self->SetBacklightViaAdb(entry, predicted, false);
                    }
                });
            });
    }
    else
    {
        SetBacklightViaAdb(entry, predicted, entry->bleHealth.online);
    }
}

void AppState::SetBacklightViaAdb(std::shared_ptr<MonitorEntry> const& entry, int predicted, bool allowBleFallback)
{
    auto addressOpt = entry->profile.NormalizedAdbAddress();
    if (!addressOpt) return;
    std::wstring address = *addressOpt;
    uint64_t generation = entry->connectionGeneration;
    auto self = shared_from_this();

    try
    {
        std::thread([self, entry, address, generation, predicted, allowBleFallback] {
            try
            {
                bool ok = Mtk::SetBacklight(address, predicted);
                if (!ok)
                {
                    auto probe = Adb::Probe(address);
                    if (!probe.online)
                    {
                        self->Post([self, entry, generation, predicted, allowBleFallback] {
                            if (entry->connectionGeneration != generation) return;
                            self->MarkPrimaryFailed(*entry, BleProtocol::TransportKind::Adb);
                            if (allowBleFallback && entry->bleHealth.online && self->m_bleManager)
                            {
                                self->m_bleManager->Send(entry->profile.id, BleProtocol::Command::Backlight(predicted), {});
                            }
                        });
                        return;
                    }
                    // 重试写入（含 RefreshPQ；predicted >= 1 时同步记账 picture_backlight / xiaomi_picture_backlight）
                    Mtk::SetBacklight(address, predicted);
                }
            }
            catch (...)
            {
            }
        }).detach();
    }
    catch (...)
    {
    }
}

void AppState::ToggleMute()
{
    if (auto entry = ActiveEntryShared())
    {
        ToggleMuteForEntry(entry);
    }
}

void AppState::ToggleMuteForEntry(std::shared_ptr<MonitorEntry> const& entry)
{
    if (entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc)
    {
        if (!entry->hasPhysicalDisplay || !entry->ddcVolume.supported || entry->gdiDeviceName.empty()) return;
        m_volumeAccelerator.Reset();
        auto cmd = DdcProtocol::ComputeToggleMute(entry->ddcMute, entry->ddcVolume.maxValue);
        entry->muted = cmd.resultingMuted;
        entry->volume = cmd.resultingVolumePercent;
        entry->lastKnownVolume = cmd.resultingVolumePercent;
        entry->ddcVolume.cachedPercent = cmd.resultingVolumePercent;
        EnsureDdcManager();
        m_ddcManager->WriteVcpAsync(entry->physicalDisplayKey, entry->gdiDeviceName, cmd.vcpCode, cmd.rawValue, {});
        Notify();
        return;
    }

    if (!entry->selection.primary) return;

    m_volumeAccelerator.Reset();

    if (*entry->selection.primary == BleProtocol::TransportKind::Bluetooth && m_bleManager)
    {
        entry->muted = !entry->muted;
        entry->volumeHoldUntil = std::chrono::steady_clock::now() + kVolumeHoldAfterRelease;
        Notify();

        bool showOsd = Config::ShowMonitorVolumeOsd().value_or(false);
        SendBleMute(entry, entry->connectionGeneration, showOsd);
        return;
    }

    if (entry->lastKnownVolume < 0) return;
    entry->muted = !entry->muted;
    if (entry->muted) entry->restoreVolume = std::max(1, entry->lastKnownVolume);
    int target = entry->muted ? 0 : std::min(entry->restoreVolume, std::max(1, static_cast<int>(entry->volumeMax)));
    entry->lastKnownVolume = target;
    entry->volume = target;
    entry->volumeHoldUntil = std::chrono::steady_clock::now() + kVolumeHoldAfterRelease;
    EnqueueAdbVolume(entry, target, {});
    Notify();
}

void AppState::SendBleMute(std::shared_ptr<MonitorEntry> const& entry, uint64_t generation, bool showOsd)
{
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    m_bleManager->Send(entry->profile.id, BleProtocol::Command::Mute(showOsd),
        [weakSelf, entry, generation, showOsd, dispatch](
            std::optional<BleProtocol::Response> const& resp,
            std::optional<int>) {
            bool hasResp = resp.has_value();
            BleProtocol::Response value = resp.value_or(BleProtocol::Response{});
            dispatch([weakSelf, entry, generation, showOsd, hasResp, value] {
                auto self = weakSelf.lock();
                if (!self || entry->connectionGeneration != generation) return;

                if (showOsd && hasResp && !value.ok && value.err == BleProtocol::kInvalidArgumentError && self->m_bleManager)
                {
                    // 旧版 APK 不支持 `MUTE 1`（但默认就会弹出显示器 OSD），无感回退 `MUTE`
                    self->SendBleMute(entry, generation, false);
                    return;
                }

                if (hasResp)
                {
                    if (value.muted) entry->muted = *value.muted;
                    if (value.volume && !entry->bleVolumeInFlight && !entry->pendingBleVolume)
                    {
                        entry->lastKnownVolume = *value.volume;
                        entry->volume = *value.volume;
                    }
                    self->Notify();
                }
                else if (entry->adbHealth.online && entry->lastKnownVolume >= 0)
                {
                    self->MarkPrimaryFailed(*entry, BleProtocol::TransportKind::Bluetooth);
                    if (entry->muted) entry->restoreVolume = std::max(1, entry->lastKnownVolume);
                    int target = entry->muted ? 0 : std::min(entry->restoreVolume, std::max(1, static_cast<int>(entry->volumeMax)));
                    entry->lastKnownVolume = target;
                    entry->volume = target;
                    self->EnqueueAdbVolume(entry, target, {});
                    self->Notify();
                }
            });
        });
}

// MARK: - 画面模式 / MiniLED 精密控光 / 同步切源 / BLE 鉴权一键修复

std::shared_ptr<AppState::MonitorEntry> AppState::ActiveEntryShared() const
{
    auto const* raw = ActiveEntry();
    if (!raw) return nullptr;
    for (auto const& candidate : m_monitors)
    {
        if (candidate.get() == raw)
        {
            return candidate;
        }
    }
    return nullptr;
}

void AppState::ApplyPictureRaw(MonitorEntry& entry, int raw)
{
    entry.rawPictureMode = raw;
    entry.pictureMode = static_cast<int>(BleProtocol::PictureModeFromRaw(raw)); // Unknown == -1
    entry.isHdr = BleProtocol::IsHdrPictureModeRaw(raw);
}

void AppState::RequestBleState(std::shared_ptr<MonitorEntry> const& entry)
{
    if (!m_bleManager || !entry->bleHealth.online)
    {
        return;
    }
    auto weakSelf = weak_from_this();
    auto monitorId = entry->profile.id;
    auto dispatch = m_dispatch;
    m_bleManager->Send(monitorId, BleProtocol::Command::State(), [weakSelf, monitorId, dispatch](
        std::optional<BleProtocol::Response> const& resp,
        std::optional<int>) {
        if (!resp || !resp->ok) return;
        auto value = *resp;
        dispatch([weakSelf, monitorId, value] {
            if (auto self = weakSelf.lock())
            {
                self->HandleBleState(monitorId, value);
            }
        });
    });
}

void AppState::RequestBleStateIfDue(std::shared_ptr<MonitorEntry> const& entry)
{
    if (!m_bleManager || !entry->bleHealth.online) return;
    auto now = std::chrono::steady_clock::now();
    if (entry->lastBleStatePollAt != std::chrono::steady_clock::time_point{} &&
        (now - entry->lastBleStatePollAt) < kBleStatePollInterval)
    {
        return;
    }
    entry->lastBleStatePollAt = now;
    RequestBleState(entry);
}

void AppState::SetPictureMode(int modeIndex)
{
    if (auto entry = ActiveEntryShared())
    {
        SetPictureModeForEntry(entry, modeIndex);
    }
}

void AppState::SetPictureModeForEntry(std::shared_ptr<MonitorEntry> const& entry, int modeIndex)
{
    if (modeIndex < 0 || modeIndex > 2 || !entry->selection.primary) return;
    ClearScreenOffForExternalWake(*entry);

    auto mode = static_cast<BleProtocol::PictureMode>(modeIndex);
    int targetRaw = BleProtocol::TargetPictureModeRaw(mode, entry->isHdr);

    // 乐观更新；切换画面模式会联动加载该模式对应的背光与控光参数，释放旧保持窗口以便随后同步最新值
    entry->pictureMode = modeIndex;
    entry->rawPictureMode = targetRaw;
    entry->pictureHoldUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    entry->backlightHoldUntil = {};
    entry->dimmingHoldUntil = {};
    Notify();

    if (*entry->selection.primary == BleProtocol::TransportKind::Bluetooth && m_bleManager)
    {
        uint64_t generation = entry->connectionGeneration;
        auto weakSelf = weak_from_this();
        auto dispatch = m_dispatch;
        m_bleManager->Send(entry->profile.id, BleProtocol::Command::PicMode(targetRaw),
            [weakSelf, entry, generation, modeIndex, dispatch](
                std::optional<BleProtocol::Response> const& resp,
                std::optional<int>) {
                dispatch([weakSelf, entry, generation, modeIndex, resp] {
                    auto self = weakSelf.lock();
                    if (!self || entry->connectionGeneration != generation) return;

                    if (resp && resp->ok)
                    {
                        entry->bleError.clear();
                        entry->pictureHoldUntil = {};
                        self->ApplyBleResponseToEntry(*entry, *resp);
                        // 主动拉取一次完整状态，同步新模式下的最新背光与控光档位
                        self->RequestBleState(entry);
                        self->Notify();
                        return;
                    }

                    switch (BleProtocol::DecideBleFallback(resp, entry->adbHealth))
                    {
                    case BleProtocol::BleFallbackAction::FallbackViaAdbKeepingBle:
                        entry->bleError.clear();
                        self->SetPictureModeViaAdb(entry, modeIndex, false);
                        break;
                    case BleProtocol::BleFallbackAction::FailoverToAdb:
                        self->MarkPrimaryFailed(*entry, BleProtocol::TransportKind::Bluetooth);
                        self->SetPictureModeViaAdb(entry, modeIndex, false);
                        break;
                    case BleProtocol::BleFallbackAction::None:
                        if (resp && BleProtocol::IsUnknownCommandError(resp->err) && entry->profile.HasValidAdb())
                        {
                            entry->bleError.clear();
                            self->SetPictureModeViaAdb(entry, modeIndex, false);
                        }
                        else
                        {
                            if (resp) entry->bleError = L"显示器未应用画面模式指令";
                            entry->pictureHoldUntil = {};
                            self->RequestBleState(entry);
                            self->Notify();
                        }
                        break;
                    }
                });
            });
    }
    else
    {
        SetPictureModeViaAdb(entry, modeIndex, entry->bleHealth.online);
    }
}

void AppState::SetPictureModeViaAdb(std::shared_ptr<MonitorEntry> const& entry, int modeIndex, bool allowBleFallback)
{
    auto addressOpt = entry->profile.NormalizedAdbAddress();
    if (!addressOpt) return;
    std::wstring address = *addressOpt;
    uint64_t generation = entry->connectionGeneration;
    bool cachedHdr = entry->isHdr;
    auto self = shared_from_this();

    try
    {
        std::thread([self, entry, address, generation, modeIndex, allowBleFallback, cachedHdr] {
            try
            {
                auto probe = Adb::Probe(address);
                if (!probe.online)
                {
                    self->Post([self, entry, generation, modeIndex, allowBleFallback] {
                        if (entry->connectionGeneration != generation) return;
                        self->MarkPrimaryFailed(*entry, BleProtocol::TransportKind::Adb);
                        if (allowBleFallback && entry->bleHealth.online)
                        {
                            self->SetPictureModeForEntry(entry, modeIndex);
                        }
                    });
                    return;
                }

                auto mode = static_cast<BleProtocol::PictureMode>(modeIndex);
                auto live = DevicePicture::ReadPictureMode(address, false);
                bool liveHdr = live ? live->isHdr : cachedHdr;
                int written = DevicePicture::SetPictureMode(address, mode, liveHdr);

                // 等待画质服务加载新模式的背光与精密控光档位后回读同步
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                auto updated = DevicePicture::ReadPictureMode(address, true);
                int updatedRaw = updated ? updated->rawValue : written;

                std::optional<int> updatedBacklight;
                if (auto rawBacklight = Adb::Shell(address, L"settings get global picture_backlight"))
                {
                    auto value = Util::ParseInt(*rawBacklight);
                    if (value && *value >= 1 && *value <= 100) updatedBacklight = value;
                }
                auto updatedDimming = DevicePicture::ReadLocalDimming(address, false);

                self->Post([self, entry, generation, probe, updatedRaw, updatedBacklight, updatedDimming] {
                    if (entry->connectionGeneration != generation) return;
                    entry->adbHealth.online = true;
                    ApplyLatencySample(entry->adbSmoothedMs, entry->adbHealth.latencyMs, probe.latencyMs);
                    entry->pictureHoldUntil = {};
                    if (updatedRaw >= 0)
                    {
                        ApplyPictureRaw(*entry, updatedRaw);
                    }
                    bool isActive = (self->ActiveEntry() == entry.get());
                    if (updatedBacklight && !(isActive && self->m_draggingBacklight))
                    {
                        entry->lastKnownBacklight = *updatedBacklight;
                        entry->backlight = *updatedBacklight;
                    }
                    if (updatedDimming)
                    {
                        entry->localDimming = static_cast<int>(*updatedDimming);
                    }
                    self->RecomputeRouting(*entry);
                    self->Notify();
                });
            }
            catch (...)
            {
            }
        }).detach();
    }
    catch (...)
    {
    }
}

void AppState::SetLocalDimming(int level)
{
    if (auto entry = ActiveEntryShared())
    {
        SetLocalDimmingForEntry(entry, level);
    }
}

void AppState::SetLocalDimmingForEntry(std::shared_ptr<MonitorEntry> const& entry, int level)
{
    if (!BleProtocol::ParseLocalDimming(level) || !entry->selection.primary) return;

    entry->localDimming = level;
    entry->dimmingHoldUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    Notify();

    if (*entry->selection.primary == BleProtocol::TransportKind::Bluetooth && m_bleManager)
    {
        uint64_t generation = entry->connectionGeneration;
        auto weakSelf = weak_from_this();
        auto dispatch = m_dispatch;
        m_bleManager->Send(entry->profile.id, BleProtocol::Command::Dimming(level),
            [weakSelf, entry, generation, level, dispatch](
                std::optional<BleProtocol::Response> const& resp,
                std::optional<int>) {
                dispatch([weakSelf, entry, generation, level, resp] {
                    auto self = weakSelf.lock();
                    if (!self || entry->connectionGeneration != generation) return;

                    if (resp && resp->ok)
                    {
                        entry->bleError.clear();
                        if (resp->localDimming && BleProtocol::ParseLocalDimming(*resp->localDimming))
                        {
                            entry->localDimming = *resp->localDimming;
                        }
                        self->Notify();
                        return;
                    }

                    switch (BleProtocol::DecideBleFallback(resp, entry->adbHealth))
                    {
                    case BleProtocol::BleFallbackAction::FallbackViaAdbKeepingBle:
                        entry->bleError.clear();
                        self->SetLocalDimmingViaAdb(entry, level, false);
                        break;
                    case BleProtocol::BleFallbackAction::FailoverToAdb:
                        self->MarkPrimaryFailed(*entry, BleProtocol::TransportKind::Bluetooth);
                        self->SetLocalDimmingViaAdb(entry, level, false);
                        break;
                    case BleProtocol::BleFallbackAction::None:
                        if (resp && BleProtocol::IsUnknownCommandError(resp->err) && entry->profile.HasValidAdb())
                        {
                            entry->bleError.clear();
                            self->SetLocalDimmingViaAdb(entry, level, false);
                        }
                        else
                        {
                            if (resp) entry->bleError = L"显示器未应用精密控光指令";
                            entry->dimmingHoldUntil = {};
                            self->RequestBleState(entry);
                            self->Notify();
                        }
                        break;
                    }
                });
            });
    }
    else
    {
        SetLocalDimmingViaAdb(entry, level, entry->bleHealth.online);
    }
}

void AppState::SetLocalDimmingViaAdb(std::shared_ptr<MonitorEntry> const& entry, int level, bool allowBleFallback)
{
    auto addressOpt = entry->profile.NormalizedAdbAddress();
    if (!addressOpt) return;
    std::wstring address = *addressOpt;
    uint64_t generation = entry->connectionGeneration;
    bool needDeployJar = !entry->jarReady;
    auto self = shared_from_this();

    try
    {
        std::thread([self, entry, address, generation, level, allowBleFallback, needDeployJar] {
            try
            {
                auto probe = Adb::Probe(address);
                if (!probe.online)
                {
                    self->Post([self, entry, generation, level, allowBleFallback] {
                        if (entry->connectionGeneration != generation) return;
                        self->MarkPrimaryFailed(*entry, BleProtocol::TransportKind::Adb);
                        if (allowBleFallback && entry->bleHealth.online)
                        {
                            self->SetLocalDimmingForEntry(entry, level);
                        }
                    });
                    return;
                }

                if (needDeployJar)
                {
                    Mtk::DeployJar(address);
                }
                DevicePicture::SetLocalDimming(address, level);
                auto verified = DevicePicture::ReadLocalDimming(address, false);
                int confirmed = verified ? static_cast<int>(*verified) : level;

                self->Post([self, entry, generation, probe, needDeployJar, confirmed] {
                    if (entry->connectionGeneration != generation) return;
                    if (needDeployJar) entry->jarReady = true;
                    entry->adbHealth.online = true;
                    ApplyLatencySample(entry->adbSmoothedMs, entry->adbHealth.latencyMs, probe.latencyMs);
                    entry->localDimming = confirmed;
                    entry->dimmingHoldUntil = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                    self->RecomputeRouting(*entry);
                    self->Notify();
                });
            }
            catch (...)
            {
            }
        }).detach();
    }
    catch (...)
    {
    }
}

void AppState::SetSyncInputSwitch(bool enabled)
{
    m_syncInputSwitch = enabled;
    Config::SetSyncInputSwitch(enabled);
    Notify();
}

bool AppState::CanRepairBleViaAdb() const
{
    auto const* entry = ActiveEntry();
    return entry &&
           !entry->bleRepairing &&
           entry->bleStatus == BleStatus::AuthFailed &&
           entry->profile.HasValidAdb();
}

void AppState::RepairBleAuthViaAdb()
{
    auto entry = ActiveEntryShared();
    if (!entry || !CanRepairBleViaAdb()) return;
    auto addressOpt = entry->profile.NormalizedAdbAddress();
    if (!addressOpt) return;

    entry->bleRepairing = true;
    entry->bleRepairMessage = L"正在通过无线 ADB 同步蓝牙 Token…";
    Notify();

    std::wstring address = *addressOpt;
    std::string monitorId = entry->profile.id;
    auto self = shared_from_this();

    auto fail = [self, entry](std::wstring message) {
        self->Post([self, entry, message = std::move(message)] {
            entry->bleRepairing = false;
            entry->bleRepairMessage = message;
            self->Notify();
        });
    };

    try
    {
        std::thread([self, entry, address, monitorId, fail] {
            BleProvisioner::ProvisionOutcome outcome;
            try
            {
                // existingToken 留空 + preserve_existing：显示器返回其当前有效 Token 与 deviceId，不改动已配对的其他主机
                outcome = BleProvisioner::ProvisionViaAdb(address, "", [self, entry](std::wstring const& message) {
                    self->Post([self, entry, message] {
                        if (!entry->bleRepairing) return;
                        entry->bleRepairMessage = message;
                        self->Notify();
                    });
                });
            }
            catch (...)
            {
                outcome.ok = false;
                outcome.errorMessage = L"修复蓝牙鉴权时发生内部错误。";
            }

            if (!outcome.ok || !BleProtocol::IsValidToken(outcome.token))
            {
                fail(outcome.errorMessage.empty() ? std::wstring(L"无法从显示器同步蓝牙 Token。") : outcome.errorMessage);
                return;
            }

            self->Post([self, entry, monitorId, outcome] {
                auto profiles = Config::LoadMonitors();
                bool found = false;
                bool changed = false;
                for (auto& profile : profiles)
                {
                    if (profile.id != monitorId) continue;
                    found = true;
                    changed = profile.bleToken != outcome.token || !profile.bleEnabled;
                    profile.bleToken = outcome.token;
                    profile.bleEnabled = true;
                    if (auto deviceId = BleProtocol::NormalizeDeviceId(outcome.deviceId))
                    {
                        changed = changed || profile.bleDeviceId != *deviceId;
                        profile.bleDeviceId = *deviceId;
                    }
                    break;
                }

                entry->bleRepairing = false;
                if (!found || !Config::SaveMonitors(profiles))
                {
                    entry->bleRepairMessage = L"已读取显示器 Token，但保存配置失败。";
                    self->Notify();
                    return;
                }

                entry->bleRepairMessage = L"已从显示器同步蓝牙 Token，正在重连…";
                self->ReloadProfiles();
                if (!changed && self->m_initialized)
                {
                    // Token 未变（鉴权被临时锁定等）：ReloadProfiles 不会重启通道，这里显式重建 BLE 会话
                    self->StartEntry(entry);
                }
                self->ReconcileOffHostDisconnect();
                self->Notify();
            });
        }).detach();
    }
    catch (...)
    {
        entry->bleRepairing = false;
        entry->bleRepairMessage = L"无法启动蓝牙鉴权修复任务。";
        Notify();
    }
}

// MARK: - 物理屏幕拓扑 / 控制目标路由

std::vector<SystemDisplay::MonitorIdentityEntry> AppState::BuildIdentityEntries() const
{
    std::vector<SystemDisplay::MonitorIdentityEntry> identities;
    identities.reserve(m_monitors.size());
    for (auto const& entry : m_monitors)
    {
        if (entry->isSyntheticExternal) continue;
        SystemDisplay::MonitorIdentityEntry item;
        item.monitorId = entry->profile.id;
        item.name = entry->profile.name;
        item.linkedDisplayKey = (entry->isAutoSoftDisconnected && !entry->pinnedDisplayKey.empty())
            ? entry->pinnedDisplayKey
            : entry->profile.linkedDisplayKey;
        item.manualDisplayOverride = entry->profile.manualDisplayOverride;
        item.isOnline = entry->selection.IsOnline();
        identities.push_back(std::move(item));
    }
    return identities;
}

std::wstring AppState::EntryName(MonitorEntry const& entry) const
{
    // 用户未手动命名时回退系统友好屏幕名
    if (Util::Trim(entry.profile.name).empty() && !entry.systemName.empty())
    {
        return entry.systemName;
    }
    return entry.profile.DisplayName();
}

SystemDisplay::DisplayInfo const* AppState::FindCachedDisplay(std::wstring const& stableKey) const
{
    if (stableKey.empty()) return nullptr;
    for (auto const& display : m_displays)
    {
        if (display.stableKey == stableKey) return &display;
    }
    return nullptr;
}

std::optional<SystemDisplay::DisplayInfo> AppState::CachedDisplayAtCursor() const
{
    POINT point{};
    if (!GetCursorPos(&point)) return std::nullopt;
    return SystemDisplay::FindDisplayAtPoint(m_displays, point.x, point.y);
}

bool AppState::ApplyDisplayMapping()
{
    auto identities = BuildIdentityEntries();
    m_displayMapping = SystemDisplay::DisplayIdentityMapper::Resolve(m_displays, identities);
    bool persistedProfilesChanged = false;
    bool mappingChanged = false;

    for (auto const& entry : m_monitors)
    {
        if (entry->isSyntheticExternal) continue;
        std::wstring previousGdi = entry->gdiDeviceName;
        std::wstring previousKey = entry->physicalDisplayKey;
        auto previousTransport = entry->physicalTransportFamily;

        entry->hasPhysicalDisplay = false;
        entry->physicalDisplayKey.clear();
        entry->gdiDeviceName.clear();
        entry->systemName.clear();
        entry->physicalBounds = RECT{};
        entry->isPortrait = false;
        entry->screenIndex = 0;
        entry->physicalTransportFamily = SystemDisplay::DisplayTransportFamily::Unknown;

        auto bound = m_displayMapping.displayKeyByMonitorId.find(entry->profile.id);
        if (bound != m_displayMapping.displayKeyByMonitorId.end())
        {
            for (size_t i = 0; i < m_displays.size(); ++i)
            {
                auto const& display = m_displays[i];
                if (display.stableKey != bound->second) continue;
                entry->hasPhysicalDisplay = true;
                entry->physicalDisplayKey = display.stableKey;
                entry->gdiDeviceName = display.gdiDeviceName;
                entry->systemName = display.friendlyName;
                entry->physicalBounds = ToRect(display.bounds);
                entry->isPortrait = display.IsPortrait();
                entry->screenIndex = static_cast<int>(i) + 1;
                entry->physicalTransportFamily = display.transportFamily;
                break;
            }
        }

        if (entry->hasPhysicalDisplay && entry->isAutoSoftDisconnected)
        {
            // 该屏幕已重新出现在活跃拓扑中（例如软重连完成或用户通过系统显示设置手动点亮）：同步解除软断开钉住状态
            SystemDisplay::CcdSoftDisconnectManager::Instance().ForgetDisconnected(entry->pinnedDisplayKey);
            auto restoredPort = entry->pinnedLocalPort;
            ClearEntrySoftDisconnectPin(*entry);
            m_offHostCoordinator.NotifyReconnectSucceeded(entry->profile.id);
            if (!entry->lockedLocalPort.has_value() && restoredPort.has_value())
            {
                entry->lockedLocalPort = restoredPort;
            }
        }
        else if (!entry->hasPhysicalDisplay && entry->isAutoSoftDisconnected)
        {
            // 软断开期间屏幕从 QDC_ONLY_ACTIVE_PATHS 暂时隐藏：保留友好名称/方向展示，且严禁清空 lockedLocalPort 与 lastClaimedPort！
            entry->systemName = entry->pinnedSystemName;
            entry->isPortrait = entry->pinnedIsPortrait;
            if (!entry->lockedLocalPort.has_value() && entry->pinnedLocalPort.has_value())
            {
                entry->lockedLocalPort = entry->pinnedLocalPort;
            }
        }
        else if (previousKey != entry->physicalDisplayKey || previousTransport != entry->physicalTransportFamily)
        {
            // 物理屏幕重新绑定或真拔线：清除端口粘性锁，使 ReconcilePortHostForEntry 立即丢弃错误端口并认领真实端口
            mappingChanged = true;
            entry->lockedLocalPort.reset();
            entry->lastClaimedPort.reset();
            entry->lastPortHostClaimAt = {};
        }

        // 自愈修正了反向交叉的 linkedDisplayKey：持久化新的绑定
        if (!m_handoff && entry->hasPhysicalDisplay && !entry->profile.linkedDisplayKey.empty()
            && entry->profile.linkedDisplayKey != entry->physicalDisplayKey)
        {
            entry->lastVerifiedReturnInput = 0;
            entry->handoffKey = ++m_nextHandoffKey;
            entry->profile.linkedDisplayKey = entry->physicalDisplayKey;
            persistedProfilesChanged = true;
        }

        // 软熄屏期间物理屏幕绑定发生变化（互换 / 热插拔）：还原旧屏 Gamma，并在新屏重新消隐
        if (entry->isScreenOff && previousGdi != entry->gdiDeviceName)
        {
            if (!previousGdi.empty()) SystemDisplay::GammaBlanker::Instance().Restore(previousGdi);
        }
        if (entry->isScreenOff && !entry->gdiDeviceName.empty())
        {
            SystemDisplay::GammaBlanker::Instance().Blank(entry->gdiDeviceName);
        }
    }

    if (persistedProfilesChanged)
    {
        std::vector<Config::MonitorProfile> healedProfiles;
        healedProfiles.reserve(m_monitors.size());
        for (auto const& e : m_monitors)
        {
            if (!e->isSyntheticExternal) healedProfiles.push_back(e->profile);
        }
        Config::SaveMonitors(healedProfiles);
        MiDisplay::AppLogger::Shared().Info("Self-healed cross-bound display orientation mapping", MiDisplay::LogCategory::Topology);
    }

    // 0. 追踪笔记本内置屏（Tier 0 WMI / LCD 调光）
    m_hasBuiltinDisplay = false;
    m_builtinDisplayName.clear();
    m_builtinDisplayKey.clear();
    m_builtinGdiDeviceName.clear();
    for (auto const& display : m_displays)
    {
        if (display.isBuiltin)
        {
            m_hasBuiltinDisplay = true;
            m_builtinDisplayName = display.friendlyName.empty() ? L"内置显示器" : display.friendlyName;
            m_builtinDisplayKey = display.stableKey;
            m_builtinGdiDeviceName = display.gdiDeviceName;
            break;
        }
    }

    // 2. 对账非智能外接显示器（Tier 2 DDC/CI、Tier 3 SoftwareGamma 与 Tier 4 Alpha 遮罩）：
    //    从系统物理屏幕拓扑自动合成独立控制条目，绝不写入 Smart Monitors 配置表，绝不污染 DisplayIdentityMapper。
    //    在存在未匹配智能显示器或刚完成 CCD 软重连的宽限期内，抑制无 EDID 的 GDI 兜底键（\\.\DISPLAYx）合成。
    bool hasUnmatchedConfiguredSmartMonitor = false;
    for (auto const& entry : m_monitors)
    {
        if (!entry->isSyntheticExternal && (!entry->hasPhysicalDisplay || entry->isAutoSoftDisconnected))
        {
            hasUnmatchedConfiguredSmartMonitor = true;
            break;
        }
    }
    uint64_t const nowMs = MonotonicNowMs();
    bool const withinSoftReconnectGrace =
        m_lastSoftReconnectAtMs > 0
        && nowMs >= m_lastSoftReconnectAtMs
        && (nowMs - m_lastSoftReconnectAtMs) < kSoftReconnectSyntheticGraceMs;

    auto isEligibleSyntheticDisplay = [&](SystemDisplay::DisplayInfo const& display) -> bool {
        if (!SystemDisplay::ShouldSuppressSyntheticExternalDisplay(
                display, hasUnmatchedConfiguredSmartMonitor, withinSoftReconnectGrace))
        {
            return true;
        }
        // 未配对智能显示器（如未绑定任何 Smart Profile 的 XMI27B3）：
        // 允许合成临时外接屏条目，自动按 Tier 2 DDC -> Tier 3 Gamma -> Tier 4 Alpha 兜底调光；
        // 配对绑定后 monitorIdByDisplayKey 命中，立即移除合成条目并还原 Gamma/Alpha，平滑升级至 Tier 1。
        if (display.IsConfigurableSmartMonitor()
            && !m_displayMapping.monitorIdByDisplayKey.contains(display.stableKey)
            && !SystemDisplay::IsGdiFallbackDisplayKey(display.stableKey, display.gdiDeviceName))
        {
            return true;
        }
        return false;
    };

    std::unordered_set<std::wstring> activeNonSmartKeys;
    for (auto const& display : m_displays)
    {
        if (isEligibleSyntheticDisplay(display))
        {
            activeNonSmartKeys.insert(display.stableKey);
        }
    }

    // 移除已物理拔除的非智能外接屏合成条目（并安全还原其 Gamma 状态）
    for (auto it = m_monitors.begin(); it != m_monitors.end();)
    {
        auto const& entry = *it;
        if (entry->isSyntheticExternal && !activeNonSmartKeys.contains(entry->physicalDisplayKey))
        {
            if (!entry->gdiDeviceName.empty())
            {
                SystemDisplay::GammaBlanker::Instance().Restore(entry->gdiDeviceName);
                AlphaDimmingOverlay::OverlayManager::Instance().Restore(entry->gdiDeviceName);
            }
            it = m_monitors.erase(it);
            mappingChanged = true;
        }
        else
        {
            ++it;
        }
    }

    // 新增或刷新当前在线的非智能外接屏
    for (size_t i = 0; i < m_displays.size(); ++i)
    {
        auto const& display = m_displays[i];
        if (!isEligibleSyntheticDisplay(display))
        {
            continue;
        }

        std::shared_ptr<MonitorEntry> entry;
        for (auto const& existing : m_monitors)
        {
            if (existing->isSyntheticExternal && existing->physicalDisplayKey == display.stableKey)
            {
                entry = existing;
                break;
            }
        }

        bool isNew = false;
        std::wstring previousGdi;
        if (!entry)
        {
            isNew = true;
            entry = std::make_shared<MonitorEntry>();
            entry->isSyntheticExternal = true;
            entry->profile.id = "ext:" + Util::WideToUtf8(display.stableKey);
            entry->profile.name = display.friendlyName.empty() ? display.gdiDeviceName : display.friendlyName;
            entry->extPref = Config::LoadExternalDisplayPref(display.stableKey, display.EdidHardwareId());
            auto evalDisp = display;
            evalDisp.isSmartMonitor = false;
            entry->backendKind = SystemDisplay::ClassifyDisplayBackend(
                evalDisp, false, entry->extPref.forceSoftwareGamma);
            entry->volumeMax = 100.0;
            int initGamma = SystemDisplay::GammaBlanker::Instance().CurrentBrightness(display.gdiDeviceName);
            entry->backlight = (entry->backendKind == SystemDisplay::DisplayBackendKind::SoftwareGamma)
                ? static_cast<double>(initGamma)
                : static_cast<double>(entry->extPref.cachedBrightness);
            entry->lastKnownBacklight = static_cast<int>(std::lround(entry->backlight));
            entry->volume = static_cast<double>(entry->extPref.cachedVolume);
            entry->lastKnownVolume = entry->extPref.cachedVolume;
            entry->ddcMute.volumePercent = entry->extPref.cachedVolume;
            entry->ddcMute.restoreVolumePercent = std::max(1, entry->extPref.cachedVolume);
            m_monitors.push_back(entry);
            mappingChanged = true;
        }
        else
        {
            previousGdi = entry->gdiDeviceName;
            entry->profile.name = display.friendlyName.empty() ? display.gdiDeviceName : display.friendlyName;
        }

        entry->hasPhysicalDisplay = true;
        entry->physicalDisplayKey = display.stableKey;
        entry->gdiDeviceName = display.gdiDeviceName;
        entry->systemName = display.friendlyName;
        entry->physicalBounds = ToRect(display.bounds);
        entry->isPortrait = display.IsPortrait();
        entry->screenIndex = static_cast<int>(i) + 1;
        entry->physicalTransportFamily = display.transportFamily;
        RecomputeEntryControlTier(*entry, &display);
        RefreshDdcResolvedInputs(*entry);

        if (entry->isScreenOff && !previousGdi.empty() && previousGdi != entry->gdiDeviceName)
        {
            SystemDisplay::GammaBlanker::Instance().Restore(previousGdi);
            AlphaDimmingOverlay::OverlayManager::Instance().Restore(previousGdi);
            if (!entry->gdiDeviceName.empty())
            {
                if (entry->controlTier == SystemDisplay::DisplayControlTier::Tier4AlphaOverlay
                    || !SystemDisplay::GammaBlanker::Instance().Blank(entry->gdiDeviceName))
                {
                    AlphaDimmingOverlay::OverlayManager::Instance().Blank(entry->gdiDeviceName);
                }
            }
        }

        if ((isNew || (!entry->ddcProbed && !entry->ddcProbing) || (!previousGdi.empty() && previousGdi != entry->gdiDeviceName))
            && m_initialized)
        {
            ProbeDdcForEntry(entry);
        }
    }

    if (m_monitors.empty())
    {
        m_selectedIndex = 0;
    }
    else if (m_selectedIndex >= static_cast<int>(m_monitors.size()))
    {
        m_selectedIndex = static_cast<int>(m_monitors.size()) - 1;
    }

    return persistedProfilesChanged || mappingChanged;
}

void AppState::RefreshPhysicalDisplays()
{
    auto prevInactive = m_inactiveAvailableDisplays;
    RefreshInactiveAvailableDisplays();
    bool const inactiveChanged = !(m_inactiveAvailableDisplays == prevInactive);

    auto displays = EnumerateSortedDisplays();
    if (displays.empty())
    {
        // 枚举瞬时失败（例如 WM_DISPLAYCHANGE 重配置窗口期）：保留上一次有效拓扑，避免丢失绑定
        UpdateRuntimeDiagnosticSummary();
        return;
    }

    bool displaysChanged = !(displays == m_displays);
    bool const originOnlyChange = displaysChanged && Calibration::IsOriginOnlyDisplayChange(m_displays, displays);
    auto hasGeometryOrRotationChange = [](
        std::vector<SystemDisplay::DisplayInfo> const& prev,
        std::vector<SystemDisplay::DisplayInfo> const& next) -> bool
    {
        if (prev.size() != next.size()) return true;
        for (size_t i = 0; i < prev.size(); ++i)
        {
            if (prev[i].stableKey != next[i].stableKey
                || prev[i].bounds != next[i].bounds
                || prev[i].pixelWidth != next[i].pixelWidth
                || prev[i].pixelHeight != next[i].pixelHeight
                || prev[i].refreshRateHz != next[i].refreshRateHz
                || PeerProtocol::NormalizeRotationDegrees(prev[i].rotationDegrees)
                    != PeerProtocol::NormalizeRotationDegrees(next[i].rotationDegrees)
                || prev[i].isPrimary != next[i].isPrimary)
            {
                return true;
            }
        }
        return false;
    };
    bool const geometryOrRotationChanged = displaysChanged && hasGeometryOrRotationChange(m_displays, displays);
    auto previousMapping = m_displayMapping;
    if (displaysChanged && !originOnlyChange && m_ddcManager)
    {
        // 防 DDC 掉线快路径：仅当活跃显示器集合/分辨率/旋转真正变化时才销毁 DDC 句柄；纯原点平移跳过
        m_ddcManager->InvalidateTopology();
    }
    m_displays = std::move(displays);
    {
        std::string const localHostId = LocalPeerHostId();
        auto& ccd = SystemDisplay::CcdSoftDisconnectManager::Instance();
        for (auto const& disp : m_displays)
        {
            if (disp.stableKey.empty()) continue;
            m_cachedDisplayMetaByKey[disp.stableKey] = disp;
            // 仅当规范常量尚未记录该屏旋转时，才从 OS 枚举补种已知旋转缓存；
            // 防止 Windows 唤醒/重连瞬时上报 0° 横屏毛刺覆写权威旋转常量。
            std::string const keyUtf8 = Util::WideToUtf8(disp.stableKey);
            if (localHostId.empty()
                || !DisplayConvergence::LookupExpectedRotation(
                        m_peerConfig.rememberedDisplayOrigins, localHostId, keyUtf8).has_value())
            {
                ccd.SetKnownDisplayRotation(disp.stableKey, disp.rotationDegrees);
            }
        }
    }
    auto const observedActiveRotations = BuildObservedActiveRotations();
    std::optional<DisplayConvergence::OsDisplayChangeGateResult> gateResult;
    if (!m_initialized)
    {
        (void)DisplayConvergence::EvaluateOsDisplayChange(
            m_displayWriteGate,
            observedActiveRotations,
            /*suppressionWindowActive=*/true);
    }
    else if (displaysChanged || !m_displayWriteGate.hasInitialized)
    {
        uint64_t const gateNowMs = MonotonicNowMs();
        bool const suppressionActive = (gateNowMs <= m_suppressOsLayoutCallbackUntilMs)
            || (gateNowMs <= m_suppressOsLayoutPushUntilMs)
            || (gateNowMs <= m_wakeUnplugGraceUntilMs)
            || m_pendingOsProjectionAfterConvergence
            || m_calibrationActive
            || static_cast<bool>(m_handoff);
        gateResult = DisplayConvergence::EvaluateOsDisplayChange(
            m_displayWriteGate,
            observedActiveRotations,
            suppressionActive);
    }
    RefreshDdcDisplayKeyMap();
    if (displaysChanged)
    {
        ClearCalibrationDragTopologyCache();
        for (auto const& d : m_displays)
        {
            if (!d.gdiDeviceName.empty())
            {
                AlphaDimmingOverlay::OverlayManager::Instance().UpdateMonitorBounds(d.gdiDeviceName);
            }
        }
    }
    bool const mappingChanged = ApplyDisplayMapping();
    if (displaysChanged || mappingChanged || !(m_displayMapping == previousMapping))
    {
        UpdateLocalSeamWarpTopology();
        SyncLocalSeamWarpMouseHook();
        if (m_hasBuiltinDisplay)
        {
            RefreshBuiltinBrightnessAsync();
        }
        MiDisplay::AppLogger::Shared().Info(
            originOnlyChange
                ? ("Display origins shifted (origin-only fast path, DDC preserved): " + std::to_string(m_displays.size()) + " active display(s)")
                : ("Display topology changed: " + std::to_string(m_displays.size()) + " active display(s)"),
            MiDisplay::LogCategory::Topology);
        if (m_initialized)
        {
            if (!originOnlyChange)
            {
                ReconcileAllPortHosts(false);
                ReconcileOffHostDisconnect();
                ReconcilePhysicalTopologyAudio();
                SyncAudioMixerRoutingAndHardware();
                SendAudioCatalogSyncToPeer();
            }
            if (m_handoff)
            {
                // HPD removes a display temporarily. Do not broadcast or persist
                // the resulting Windows desktop reflow as a user calibration.
                m_handoff->layoutDirty = true;
            }
            else if (displaysChanged && gateResult.has_value())
            {
                switch (gateResult->action)
                {
                case DisplayConvergence::OsDisplayChangeGateAction::InitialBaseline:
                    SyncLocalOsLayoutChangeToUnified(
                        /*refreshLocalPositionsFromOs=*/false,
                        "initial_baseline");
                    break;

                case DisplayConvergence::OsDisplayChangeGateAction::ActiveSetChanged:
                {
                    // 结构性活跃集增减（HPD / 软断开 / 软重连 / 唤醒 / 物理 OSD 切源）：
                    // 100% 严禁覆写规范物理常量，仅运行期对齐 + 电平触发对账 + 收敛后投影；
                    // 同步延长回调抑制窗口（> 1800ms 投影等待上限），杜绝重排 WM_DISPLAYCHANGE 溜进稳态写入路径。
                    uint64_t const activeSetNowMs = MonotonicNowMs();
                    m_suppressOsLayoutCallbackUntilMs = std::max(
                        m_suppressOsLayoutCallbackUntilMs, activeSetNowMs + 2300ULL);
                    SyncLocalOsLayoutChangeToUnified(
                        /*refreshLocalPositionsFromOs=*/false,
                        "active_set_changed");
                    if (!m_calibrationActive && !m_handoff && !m_inLevelTriggeredReconcile)
                    {
                        ReconcileLevelTriggeredActiveDisplays("wm_displaychange");
                        m_pendingOsProjectionAfterConvergence = true;
                        if (m_osProjectionPendingSinceMs == 0)
                        {
                            m_osProjectionPendingSinceMs = MonotonicNowMs();
                        }
                        ScheduleOrRunConvergedOsProjection("active_set_changed");
                    }
                    break;
                }

                case DisplayConvergence::OsDisplayChangeGateAction::SuppressedWindow:
                    if (MonotonicNowMs() > m_suppressOsLayoutCallbackUntilMs)
                    {
                        SyncLocalOsLayoutChangeToUnified(
                            /*refreshLocalPositionsFromOs=*/false,
                            "suppressed_display_change");
                        if (!m_calibrationActive && !m_handoff && !m_inLevelTriggeredReconcile)
                        {
                            ReconcileLevelTriggeredActiveDisplays("suppressed_wm_displaychange");
                            if (m_pendingOsProjectionAfterConvergence
                                || MonotonicNowMs() <= m_suppressOsLayoutPushUntilMs)
                            {
                                m_pendingOsProjectionAfterConvergence = true;
                                if (m_osProjectionPendingSinceMs == 0)
                                {
                                    m_osProjectionPendingSinceMs = MonotonicNowMs();
                                }
                                ScheduleOrRunConvergedOsProjection("suppressed_display_change");
                            }
                        }
                    }
                    else
                    {
                        SendPeerTopologyIfConnected();
                    }
                    break;

                case DisplayConvergence::OsDisplayChangeGateAction::AllowStationaryOsEdit:
                {
                    // 二次守卫：若上方 ReconcileOffHostDisconnect 刚刚武装抑制窗口，按抑制处理，绝不写常量
                    uint64_t const postReconcileNowMs = MonotonicNowMs();
                    bool const postSuppressed = (postReconcileNowMs <= m_suppressOsLayoutCallbackUntilMs)
                        || (postReconcileNowMs <= m_suppressOsLayoutPushUntilMs)
                        || (postReconcileNowMs <= m_wakeUnplugGraceUntilMs)
                        || m_pendingOsProjectionAfterConvergence
                        || m_calibrationActive
                        || static_cast<bool>(m_handoff);
                    if (postSuppressed)
                    {
                        SyncLocalOsLayoutChangeToUnified(
                            /*refreshLocalPositionsFromOs=*/false,
                            "post_reconcile_suppressed");
                    }
                    else if (geometryOrRotationChanged)
                    {
                        auto const localTopo = BuildLocalPeerTopology();
                        int64_t const stampMs = CanonicalNowMs();
                        std::optional<PeerProtocol::UnifiedWorkspaceLayout> existingOpt =
                            m_peerConfig.unifiedLayout.IsEmpty()
                                ? std::nullopt
                                : std::optional<PeerProtocol::UnifiedWorkspaceLayout>(m_peerConfig.unifiedLayout);
                        auto observedLayout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                            existingOpt,
                            localTopo,
                            m_peerTopology,
                            stampMs,
                            /*refreshLocalPositionsFromOs=*/true,
                            &m_peerConfig.rememberedDisplayOrigins,
                            &m_physicalTopology);
                        std::vector<PeerProtocol::UnifiedDisplayPlacement> observedLocals;
                        for (auto const& d : observedLayout.displays)
                        {
                            if (d.hostId == localTopo.hostId)
                            {
                                observedLocals.push_back(d);
                            }
                        }
                        // 用户在 Windows 设置里改了分辨率 / 刷新率（60Hz -> 144Hz）：把当前真实模式作为托管提示一并落盘广播
                        auto const stationaryModeHints = BuildLocalModeHints(/*seedNativeForNewKeys=*/false);
                        auto const stationaryRes = DisplayConvergence::ApplyStationaryOsChangeWithSandwichGuard(
                            m_peerConfig.rememberedDisplayOrigins,
                            localTopo.hostId,
                            observedLocals,
                            m_peerConfig.unifiedLayout,
                            &m_physicalTopology,
                            stampMs,
                            &stationaryModeHints);
                        // 将夹心保轴冻结后的规范坐标回写到 observedLayout，确保内存/落盘/对端完全一致
                        for (auto& d : observedLayout.displays)
                        {
                            if (d.hostId != localTopo.hostId) continue;
                            std::string const origKey =
                                PeerProtocol::MakeRememberedDisplayOriginKey(d.hostId, d.displayKey);
                            if (auto it = m_peerConfig.rememberedDisplayOrigins.find(origKey);
                                it != m_peerConfig.rememberedDisplayOrigins.end())
                            {
                                d.xMm = it->second.xMm;
                                d.yMm = it->second.yMm;
                                if (it->second.rotationDegrees >= 0)
                                {
                                    d.rotationDegrees =
                                        PeerProtocol::NormalizeRotationDegrees(it->second.rotationDegrees);
                                }
                            }
                        }
                        observedLayout.applyToSystem = false;
                        m_peerConfig.unifiedLayout = std::move(observedLayout);
                        SeedKnownDisplayRotationsFromCanonicalOrigins();
                        Config::SavePeerAuthoritativeLayout(
                            m_peerConfig.unifiedLayout,
                            &m_peerConfig.rememberedDisplayOrigins,
                            &m_physicalTopology);
                        MiDisplay::AppLogger::Shared().Info(
                            "Stationary OS display edit persisted authoritatively (updatedKeys="
                                + std::to_string(stationaryRes.updatedKeys.size())
                                + ", rotationChanged=" + std::to_string(gateResult->rotationChangedKeys.size()) + ")",
                            MiDisplay::LogCategory::Topology);
                        SendPeerTopologyIfConnected();
                        SendPeerLayoutIfConnected(false);
                    }
                    else
                    {
                        SendPeerTopologyIfConnected();
                    }
                    break;
                }
                }
            }
            else
            {
                SendPeerTopologyIfConnected();
            }
        }
        if (m_calibrationActive)
        {
            RefreshCalibrationOverlayAndKvm();
        }
        UpdateRuntimeDiagnosticSummary();
        Notify();
    }
    else if (m_initialized)
    {
        if (inactiveChanged)
        {
            ReconcileAllPortHosts(false);
        }
        ReconcileOffHostDisconnect();
        UpdateRuntimeDiagnosticSummary();
        if (inactiveChanged)
        {
            ReconcilePhysicalTopologyAudio();
            SendAudioCatalogSyncToPeer();
            SendPeerTopologyIfConnected();
            Notify();
        }
    }
    else
    {
        UpdateRuntimeDiagnosticSummary();
    }
}

std::wstring AppState::ResolveLiveGdiDeviceName(MonitorEntry const& entry) const
{
    auto liveDisplays = SystemDisplay::EnumerateActiveDisplays();
    auto const& displays = liveDisplays.empty() ? m_displays : liveDisplays;
    if (displays.empty()) return {};

    auto liveMapping = SystemDisplay::DisplayIdentityMapper::Resolve(displays, BuildIdentityEntries());
    auto it = liveMapping.displayKeyByMonitorId.find(entry.profile.id);
    if (it == liveMapping.displayKeyByMonitorId.end()) return {};

    for (auto const& d : displays)
    {
        if (d.IsConfigurableSmartMonitor() && d.stableKey == it->second)
        {
            return d.gdiDeviceName;
        }
    }
    return {};
}

bool AppState::CanSwapDisplayBindings() const
{
    return !m_handoff && SystemDisplay::DisplayIdentityMapper::CanSwapBindings(m_displays, BuildIdentityEntries());
}

void AppState::SwapDisplayBindings()
{
    if (m_handoff) return;
    auto swapped = SystemDisplay::DisplayIdentityMapper::SwapBindings(m_displays, BuildIdentityEntries());
    if (!swapped) return;

    std::vector<Config::MonitorProfile> profiles;
    profiles.reserve(m_monitors.size());
    for (auto const& entry : m_monitors)
    {
        if (entry->isSyntheticExternal) continue;
        auto it = swapped->find(entry->profile.id);
        if (it != swapped->end())
        {
            entry->lastVerifiedReturnInput = 0;
            entry->handoffKey = ++m_nextHandoffKey;
            entry->profile.linkedDisplayKey = it->second;
            entry->profile.manualDisplayOverride = true;
        }
        profiles.push_back(entry->profile);
    }
    Config::SaveMonitors(profiles);
    ApplyDisplayMapping();
    if (m_initialized)
    {
        ReconcileAllPortHosts(true);
        SyncAudioMixerRoutingAndHardware();
        SendAudioCatalogSyncToPeer();
    }

    MiDisplay::AppLogger::Shared().Info("Display bindings swapped", MiDisplay::LogCategory::Topology);

    // 单一 HUD 载荷：在当前选中显示器互换后的新物理屏幕上弹出识别反馈
    if (auto active = ActiveEntryShared(); active && active->hasPhysicalDisplay)
    {
        if (auto const* display = FindCachedDisplay(active->physicalDisplayKey))
        {
            PublishDisplayIdentify(*display, L"已互换屏幕对应",
                EntryName(*active) + L" → 屏幕 " + std::to_wstring(active->screenIndex));
            return;
        }
    }
    Notify();
}

bool AppState::CanIdentifyPeerDisplays() const
{
    return !m_shutdownPrepared && m_peerLink && m_peerState.paired && m_peerState.controlConnected
        && m_displayIdentifySession && m_displayIdentifySession == m_lastPeerControlSessionGen
        && m_peerTopology && m_peerTopology->supportsDisplayIdentify
        && !m_peerState.peerHostId.empty() && m_peerTopology->hostId == m_peerState.peerHostId
        && m_peerLink->IsCurrentSession(false, m_displayIdentifySession);
}

std::string AppState::IdentifyDisplays(std::vector<DisplayIdentify::Selection> const& selection)
{
    if (selection.empty() || selection.size() > DisplayIdentify::kMaxTargets) return "denied";
    auto local = BuildLocalPeerTopology();
    local.hostId = LocalPeerHostId();
    auto const batch = DisplayIdentify::Outgoing(selection, BuildResolvedPhysicalTopology(local), local,
        CanIdentifyPeerDisplays() ? &*m_peerTopology : nullptr);
    bool sent = false;
    if (auto json = PeerProtocol::SerializeDisplayIdentify(batch.remote); json && CanIdentifyPeerDisplays())
        sent = m_peerLink->SendDisplayIdentify(*json, m_displayIdentifySession, m_peerState.peerHostId);
    bool const shown = !batch.local.empty() && OnDisplayIdentify && OnDisplayIdentify(batch.local);
    return batch.Result(shown, sent);
}

void AppState::IdentifyMonitor(int index)
{
    auto identities = BuildIdentityEntries();
    if (index == -1 && !m_displays.empty())
    {
        // 单次快照原子广播全屏识别指令，由 UI 进程同步遍历全部物理屏一次性弹出独立识别卡，彻底消除 35ms 覆盖竞态
        HudPayload hud;
        hud.mode = TrayProtocol::HudMode::DisplayIdentifyAll;
        m_hud = std::move(hud);
        PublishHud();
        return;
    }

    std::optional<SystemDisplay::DisplayInfo> display;
    if (index >= 100)
    {
        size_t displayIndex = static_cast<size_t>(index - 100);
        if (displayIndex < m_displays.size()) display = m_displays[displayIndex];
    }
    else if (index >= 0 && index < static_cast<int>(m_monitors.size()))
    {
        auto const& entry = m_monitors[static_cast<size_t>(index)];
        if (entry->hasPhysicalDisplay)
        {
            if (auto const* found = FindCachedDisplay(entry->physicalDisplayKey)) display = *found;
        }
    }
    if (!display)
    {
        // 未绑定物理屏幕：回退到主屏（再退而求其次取第一块）
        for (auto const& candidate : m_displays)
        {
            if (candidate.isPrimary) { display = candidate; break; }
        }
        if (!display && !m_displays.empty()) display = m_displays.front();
    }
    if (!display) return;

    PublishDisplayIdentify(*display,
        SystemDisplay::DisplayIdentityMapper::ResolvedDisplayTitle(*display, identities, m_displayMapping),
        display->Subtitle());
}

std::optional<SystemDisplay::DisplayInfo> AppState::FindLocalBuiltinDisplay() const
{
    for (auto const& disp : m_displays)
    {
        if (disp.isBuiltin)
        {
            return disp;
        }
    }
    if (!m_builtinDisplayKey.empty())
    {
        if (auto const* found = FindCachedDisplay(m_builtinDisplayKey))
        {
            return *found;
        }
    }
    return std::nullopt;
}

std::optional<SystemDisplay::DisplayInfo> AppState::FindLocalDisplayByKeyOrGroup(
    std::string const& targetDisplayKey,
    std::string const& physicalGroupId) const
{
    if (!targetDisplayKey.empty())
    {
        std::wstring const targetKeyW = Util::Utf8ToWide(targetDisplayKey);
        for (auto const& disp : m_displays)
        {
            if (OffHostDisconnect::Detail::DisplayKeysEqual(disp.stableKey, targetKeyW))
            {
                return disp;
            }
        }
    }
    if (!physicalGroupId.empty())
    {
        auto const resolved = BuildResolvedPhysicalTopology();
        std::string const localHostId = LocalPeerHostId();
        for (auto const& mon : resolved.monitors)
        {
            bool const matchGroup = (mon.groupId.has_value() && *mon.groupId == physicalGroupId)
                || mon.stableKey == physicalGroupId
                || mon.stableKey == ("grp:" + physicalGroupId);
            if (!matchGroup) continue;
            if (!mon.localDisplayKey.empty())
            {
                std::wstring const localKeyW = Util::Utf8ToWide(mon.localDisplayKey);
                for (auto const& disp : m_displays)
                {
                    if (OffHostDisconnect::Detail::DisplayKeysEqual(disp.stableKey, localKeyW))
                    {
                        return disp;
                    }
                }
            }
            for (auto const& ep : mon.endpointKeys)
            {
                auto parsed = PhysicalTopology::ParseEndpointKey(ep);
                if (!parsed || parsed->first != localHostId) continue;
                std::wstring const epKeyW = Util::Utf8ToWide(parsed->second);
                for (auto const& disp : m_displays)
                {
                    if (OffHostDisconnect::Detail::DisplayKeysEqual(disp.stableKey, epKeyW))
                    {
                        return disp;
                    }
                }
            }
            break;
        }
    }
    return std::nullopt;
}

std::shared_ptr<AppState::MonitorEntry> AppState::FindOnlineSmartEntryForGroupOrKey(
    std::string const& physicalGroupId,
    std::string const& targetDisplayKey,
    std::string* outPeerDisplayKey,
    std::string* outGroupId) const
{
    auto const resolved = BuildResolvedPhysicalTopology();
    std::string const localHostId = LocalPeerHostId();

    auto findPeerKeyInMonitor = [&](PhysicalTopology::ResolvedPhysicalMonitor const& mon) -> std::string {
        for (auto const& ep : mon.endpointKeys)
        {
            auto parsed = PhysicalTopology::ParseEndpointKey(ep);
            if (parsed && parsed->first != localHostId)
            {
                return parsed->second;
            }
        }
        return {};
    };

    auto matchSmartByDisplayKeys = [&](std::vector<std::wstring> const& localKeysW) -> std::shared_ptr<MonitorEntry> {
        for (auto const& entry : m_monitors)
        {
            if (!entry || entry->isSyntheticExternal || !IsEntryOnline(*entry)) continue;
            for (auto const& lk : localKeysW)
            {
                if (OffHostDisconnect::Detail::DisplayKeysEqual(entry->physicalDisplayKey, lk)
                    || OffHostDisconnect::Detail::DisplayKeysEqual(entry->pinnedDisplayKey, lk)
                    || OffHostDisconnect::Detail::DisplayKeysEqual(entry->profile.linkedDisplayKey, lk))
                {
                    return entry;
                }
            }
        }
        return nullptr;
    };

    auto matchSmartByPeerKey = [&](std::string const& peerKey) -> std::shared_ptr<MonitorEntry> {
        if (peerKey.empty() || !m_peerTopology.has_value()) return nullptr;
        std::wstring const peerKeyW = Util::Utf8ToWide(peerKey);
        for (auto const& pd : m_peerTopology->displays)
        {
            if (!OffHostDisconnect::Detail::DisplayKeysEqual(Util::Utf8ToWide(pd.displayKey), peerKeyW)) continue;
            auto normSid = BleProtocol::NormalizeDeviceId(pd.smartMonitorId);
            if (!normSid.has_value()) continue;
            for (auto const& entry : m_monitors)
            {
                if (!entry || entry->isSyntheticExternal || !IsEntryOnline(*entry)) continue;
                auto entrySid = BleProtocol::NormalizeDeviceId(entry->profile.bleDeviceId);
                if (entrySid.has_value() && *entrySid == *normSid)
                {
                    return entry;
                }
            }
        }
        return nullptr;
    };

    if (!physicalGroupId.empty())
    {
        for (auto const& mon : resolved.monitors)
        {
            bool const matchGroup = (mon.groupId.has_value() && *mon.groupId == physicalGroupId)
                || mon.stableKey == physicalGroupId
                || mon.stableKey == ("grp:" + physicalGroupId);
            if (!matchGroup) continue;
            std::vector<std::wstring> localKeysW;
            if (!mon.localDisplayKey.empty()) localKeysW.push_back(Util::Utf8ToWide(mon.localDisplayKey));
            for (auto const& ep : mon.endpointKeys)
            {
                auto parsed = PhysicalTopology::ParseEndpointKey(ep);
                if (parsed && parsed->first == localHostId)
                {
                    localKeysW.push_back(Util::Utf8ToWide(parsed->second));
                }
            }
            std::string const peerKey = findPeerKeyInMonitor(mon);
            std::string const resolvedGid = mon.groupId.value_or(mon.stableKey);
            if (auto smart = matchSmartByDisplayKeys(localKeysW))
            {
                if (outPeerDisplayKey) *outPeerDisplayKey = !peerKey.empty() ? peerKey : targetDisplayKey;
                if (outGroupId) *outGroupId = resolvedGid;
                return smart;
            }
            if (auto smart = matchSmartByPeerKey(peerKey))
            {
                if (outPeerDisplayKey) *outPeerDisplayKey = !peerKey.empty() ? peerKey : targetDisplayKey;
                if (outGroupId) *outGroupId = resolvedGid;
                return smart;
            }
            break;
        }
    }

    if (!targetDisplayKey.empty())
    {
        std::wstring const targetKeyW = Util::Utf8ToWide(targetDisplayKey);
        if (auto smart = matchSmartByDisplayKeys({ targetKeyW }))
        {
            if (outPeerDisplayKey) *outPeerDisplayKey = targetDisplayKey;
            if (outGroupId) *outGroupId = physicalGroupId;
            return smart;
        }
        if (auto smart = matchSmartByPeerKey(targetDisplayKey))
        {
            if (outPeerDisplayKey) *outPeerDisplayKey = targetDisplayKey;
            if (outGroupId) *outGroupId = physicalGroupId;
            return smart;
        }
    }

    return nullptr;
}

std::optional<std::pair<std::string, std::string>> AppState::FindPeerSmartRelayForMonitor(
    PhysicalTopology::ResolvedPhysicalMonitor const& mon) const
{
    if (!m_peerState.controlConnected || !m_peerTopology.has_value() || !mon.merged || !mon.activeOnLocal)
    {
        return std::nullopt;
    }
    std::string const localHostId = LocalPeerHostId();
    std::string peerKey;
    for (auto const& ep : mon.endpointKeys)
    {
        auto parsed = PhysicalTopology::ParseEndpointKey(ep);
        if (parsed && parsed->first != localHostId)
        {
            peerKey = parsed->second;
            break;
        }
    }
    if (peerKey.empty()) return std::nullopt;

    std::wstring const peerKeyW = Util::Utf8ToWide(peerKey);
    PeerProtocol::PeerDisplayDescriptor const* peerDesc = nullptr;
    for (auto const& pd : m_peerTopology->displays)
    {
        if (OffHostDisconnect::Detail::DisplayKeysEqual(Util::Utf8ToWide(pd.displayKey), peerKeyW))
        {
            peerDesc = &pd;
            break;
        }
    }
    if (!peerDesc) return std::nullopt;

    auto normPeerSmartId = BleProtocol::NormalizeDeviceId(peerDesc->smartMonitorId);
    if (!normPeerSmartId.has_value() || normPeerSmartId->empty())
    {
        return std::nullopt;
    }

    bool peerClaimsSmart = false;
    for (auto const& claim : m_peerTopology->smartPortClaims)
    {
        auto normClaim = BleProtocol::NormalizeDeviceId(claim.smartMonitorId);
        if (normClaim.has_value() && *normClaim == *normPeerSmartId)
        {
            peerClaimsSmart = true;
            break;
        }
    }
    if (!peerClaimsSmart && mon.hardwareSwitchKind != PhysicalTopology::HardwareSwitchKind::Smart)
    {
        return std::nullopt;
    }

    std::string const groupId = mon.groupId.value_or(mon.stableKey);
    return std::make_pair(groupId, peerKey);
}

AppState::RoutedTarget AppState::ResolveTargetMonitor(
    Hotkeys::ControlTargetConfig const& target,
    bool liveCursor,
    bool isBrightness) const
{
    RoutedTarget result;
    auto selected = ActiveEntryShared();

    switch (target.mode)
    {
    case Hotkeys::ControlTargetMode::AllOnline:
        for (auto const& entry : m_monitors)
        {
            if (IsEntryOnline(*entry)) result.entries.push_back(entry);
        }
        break;

    case Hotkeys::ControlTargetMode::SelectedMonitor:
        if (selected) result.entries.push_back(selected);
        break;

    case Hotkeys::ControlTargetMode::FixedMonitor:
        for (auto const& entry : m_monitors)
        {
            if (entry->profile.id == target.fixedMonitorId)
            {
                result.entries.push_back(entry);
                break;
            }
        }
        // 固定显示器已被删除时回退当前选中显示器
        if (result.entries.empty() && selected) result.entries.push_back(selected);
        break;

    case Hotkeys::ControlTargetMode::CursorScreen:
    {
        auto display = liveCursor ? SystemDisplay::DisplayAtCursor() : CachedDisplayAtCursor();
        if (!display)
        {
            // 严格跟指针：无法命中物理屏幕时直接放行，绝不跨屏回退到另一台显示器
            result.passThrough = true;
            break;
        }
        result.display = display;
        if (display->isBuiltin)
        {
            if (isBrightness)
            {
                result.targetBuiltin = true;
                result.passThrough = false;
            }
            else
            {
                // 音量键停在内置屏时放行给系统
                result.passThrough = true;
            }
            break;
        }

        std::optional<PhysicalTopology::ResolvedPhysicalMonitor> matchedTopoMon;
        if (isBrightness)
        {
            auto const resolvedTopo = BuildResolvedPhysicalTopology();
            for (auto const& mon : resolvedTopo.monitors)
            {
                if (!mon.localDisplayKey.empty()
                    && OffHostDisconnect::Detail::DisplayKeysEqual(
                        Util::Utf8ToWide(mon.localDisplayKey), display->stableKey))
                {
                    matchedTopoMon = mon;
                    break;
                }
            }
            // 物理拓扑归属校验：合并屏归属对端（!activeOnLocal）时拒绝本机误调
            if (matchedTopoMon.has_value() && matchedTopoMon->merged && !matchedTopoMon->activeOnLocal)
            {
                result.passThrough = true;
                break;
            }
        }

        if (!display->IsConfigurableSmartMonitor())
        {
            // 非智能外接屏（Tier 2 DDC/CI 或 Tier 3 SoftwareGamma）：路由至对应合成控制条目
            for (auto const& entry : m_monitors)
            {
                if (entry->isSyntheticExternal && entry->physicalDisplayKey == display->stableKey)
                {
                    result.entries.push_back(entry);
                    break;
                }
            }
            if (result.entries.empty()) result.passThrough = true;
            break;
        }

        // 实时光标路径使用即时 DisplayIdentityMapper::Resolve，避免热插拔窗口期沿用陈旧绑定
        std::optional<std::string> resolvedMonitorId;
        if (liveCursor)
        {
            auto liveDisplays = SystemDisplay::EnumerateActiveDisplays();
            auto const& displaysToUse = liveDisplays.empty() ? m_displays : liveDisplays;
            auto liveMapping = SystemDisplay::DisplayIdentityMapper::Resolve(displaysToUse, BuildIdentityEntries());
            auto bound = liveMapping.monitorIdByDisplayKey.find(display->stableKey);
            if (bound != liveMapping.monitorIdByDisplayKey.end())
            {
                resolvedMonitorId = bound->second;
            }
        }
        else
        {
            auto bound = m_displayMapping.monitorIdByDisplayKey.find(display->stableKey);
            if (bound != m_displayMapping.monitorIdByDisplayKey.end())
            {
                resolvedMonitorId = bound->second;
            }
        }

        if (resolvedMonitorId)
        {
            for (auto const& entry : m_monitors)
            {
                if (entry->profile.id == *resolvedMonitorId)
                {
                    result.entries.push_back(entry);
                    break;
                }
            }
        }
        bool const hasOnlineLocalSmart = !result.entries.empty()
            && !result.entries.front()->isSyntheticExternal
            && IsEntryOnline(*result.entries.front());
        if (isBrightness && !hasOnlineLocalSmart && matchedTopoMon.has_value() && matchedTopoMon->activeOnLocal)
        {
            // 本机无在线智能屏控制器但对端已配对该合并屏：借道对端 BLE/ADB 中继（0x16 relayExecutionOnly=true）
            if (auto relay = FindPeerSmartRelayForMonitor(*matchedTopoMon))
            {
                result.entries.clear();
                result.peerSmartRelay = true;
                result.peerSmartGroupId = std::move(relay->first);
                result.peerSmartDisplayKey = std::move(relay->second);
                result.passThrough = false;
                break;
            }
        }
        if (result.entries.empty())
        {
            for (auto const& entry : m_monitors)
            {
                if (entry->isSyntheticExternal && entry->physicalDisplayKey == display->stableKey)
                {
                    result.entries.push_back(entry);
                    break;
                }
            }
        }
        if (result.entries.empty()) result.passThrough = true; // 未绑定任何显示器配置的智能外接屏
        break;
    }
    }
    return result;
}

AppState::RoutedTarget AppState::ResolveBrightnessTarget(bool liveCursor) const
{
    return ResolveTargetMonitor(m_hotkeyConfig.brightnessTarget, liveCursor, /*isBrightness=*/true);
}

bool AppState::CanCaptureVolumeKeysForTarget() const
{
    auto route = ResolveTargetMonitor(m_hotkeyConfig.volumeTarget, false);
    bool monitorSupportsVolume = false;
    for (auto const& entry : route.entries)
    {
        if (CanEntryCaptureVolumeKeys(*entry))
        {
            monitorSupportsVolume = true;
            break;
        }
    }
    bool const cursorOnExternal = !route.passThrough && !route.entries.empty();
    return ShouldCaptureMonitorVolume(m_audioRoutingMode, m_activeAudioOutput, cursorOnExternal, monitorSupportsVolume);
}

bool AppState::VolumeTargetFollowsCursor() const
{
    return m_hotkeyConfig.volumeTarget.mode == Hotkeys::ControlTargetMode::CursorScreen;
}

bool AppState::SelectedIsPortrait() const
{
    auto const* entry = ActiveEntry();
    return entry && entry->isPortrait;
}

void AppState::ReloadHotkeyConfig()
{
    m_hotkeyConfig = Config::LoadHotkeys();
    for (auto action : Hotkeys::kAllHotkeyActions)
    {
        if (Hotkeys::IsInputSwitchAction(action))
        {
            m_hotkeyConfig.ClearBinding(action);
        }
    }
    m_brightnessAccelerator.Reset();
    RefreshVolumeHookCache();
}

void AppState::SetShowPictureControls(bool show)
{
    Config::SetShowPictureControlsInPanel(show);
    m_showPictureControls = show;
    Notify();
}

void AppState::SetShowDisplayCard(bool show)
{
    Config::SetShowDisplayCardInPanel(show);
    m_showDisplayCard = show;
    Notify();
}

// MARK: - HUD 多模态载荷

void AppState::FillHudTarget(
    HudPayload& hud,
    MonitorEntry const* entry,
    std::optional<SystemDisplay::DisplayInfo> const& display) const
{
    hud.hasTargetRect = false;
    hud.targetRect = RECT{};
    hud.screenIndex = 1;
    hud.isPortrait = false;
    hud.badge.clear();

    std::wstring key;
    std::wstring tag;
    if (display)
    {
        hud.targetRect = ToRect(display->bounds);
        hud.hasTargetRect = display->bounds.Width() > 0 && display->bounds.Height() > 0;
        hud.isPortrait = display->IsPortrait();
        key = display->stableKey;
        tag = display->spatialTag;
    }
    else if (entry && entry->hasPhysicalDisplay)
    {
        hud.targetRect = entry->physicalBounds;
        hud.hasTargetRect = entry->physicalBounds.right > entry->physicalBounds.left &&
                            entry->physicalBounds.bottom > entry->physicalBounds.top;
        hud.isPortrait = entry->isPortrait;
        key = entry->physicalDisplayKey;
    }

    for (size_t i = 0; i < m_displays.size(); ++i)
    {
        if (!key.empty() && m_displays[i].stableKey == key)
        {
            hud.screenIndex = static_cast<int>(i) + 1;
            if (tag.empty()) tag = m_displays[i].spatialTag;
            break;
        }
    }
    if (hud.hasTargetRect) hud.badge = ScreenBadge(hud.screenIndex, tag);
}

void AppState::PublishHud()
{
    Notify();
    if (OnHudFeedback)
    {
        OnHudFeedback();
    }
    else if (OnVolumeKeyFeedback)
    {
        OnVolumeKeyFeedback();
    }
}

void AppState::PublishVolumeHud(
    std::shared_ptr<MonitorEntry> const& entry,
    std::optional<SystemDisplay::DisplayInfo> const& display)
{
    HudPayload hud;
    hud.mode = TrayProtocol::HudMode::Volume;
    hud.value = static_cast<int>(std::lround(entry->volume));
    hud.max = std::max(1, static_cast<int>(std::lround(entry->volumeMax)));
    hud.muted = entry->muted;
    hud.headline = EntryName(*entry);
    FillHudTarget(hud, entry.get(), display);
    m_hud = std::move(hud);
    PublishHud();
}

void AppState::PublishBrightnessHud(
    std::shared_ptr<MonitorEntry> const& entry,
    int level,
    std::optional<SystemDisplay::DisplayInfo> const& display)
{
    HudPayload hud;
    hud.mode = TrayProtocol::HudMode::Brightness;
    hud.value = std::clamp(level, 0, 100);
    hud.max = 100;
    hud.headline = entry ? EntryName(*entry) : L"显示器";
    hud.subtitle = L"亮度";
    FillHudTarget(hud, entry.get(), display);
    m_hud = std::move(hud);
    PublishHud();
}

void AppState::PublishBuiltinBrightnessHud(
    int percent,
    std::optional<SystemDisplay::DisplayInfo> const& display)
{
    auto targetDisplay = display.has_value() ? display : FindLocalBuiltinDisplay();
    HudPayload hud;
    hud.mode = TrayProtocol::HudMode::Brightness;
    hud.value = std::clamp(percent, 0, 100);
    hud.max = 100;
    if (!m_builtinDisplayName.empty())
    {
        hud.headline = m_builtinDisplayName;
    }
    else if (targetDisplay.has_value() && !targetDisplay->friendlyName.empty())
    {
        hud.headline = targetDisplay->friendlyName;
    }
    else
    {
        hud.headline = L"内置屏幕";
    }
    hud.subtitle = L"亮度";
    FillHudTarget(hud, nullptr, targetDisplay);
    m_hud = std::move(hud);
    PublishHud();
}

void AppState::PublishSliderBrightnessHud(int monitorSlot, int percent)
{
    if (monitorSlot < 0 || monitorSlot >= static_cast<int>(m_monitors.size()))
    {
        return;
    }
    auto const& entry = m_monitors[static_cast<size_t>(monitorSlot)];
    if (!entry) return;
    std::optional<SystemDisplay::DisplayInfo> dispOpt;
    if (entry->hasPhysicalDisplay && !entry->physicalDisplayKey.empty())
    {
        if (auto const* found = FindCachedDisplay(entry->physicalDisplayKey))
        {
            dispOpt = *found;
        }
    }
    PublishBrightnessHud(entry, std::clamp(percent, 0, 100), dispOpt);
}

bool AppState::SetBrightnessForSlot(int monitorSlot, int value, bool* outHandledRemotely)
{
    if (outHandledRemotely) *outHandledRemotely = false;
    if (monitorSlot < 0 || monitorSlot >= static_cast<int>(m_monitors.size()) || value < 0 || value > 100)
    {
        return false;
    }
    auto const& entry = m_monitors[static_cast<size_t>(monitorSlot)];
    if (!entry) return false;
    SelectMonitor(monitorSlot);

    int const clamped = std::clamp(value, 1, 100);
    std::wstring const monKeyW = !entry->physicalDisplayKey.empty()
        ? entry->physicalDisplayKey
        : (!entry->pinnedDisplayKey.empty() ? entry->pinnedDisplayKey : entry->profile.linkedDisplayKey);

    auto const resolved = BuildResolvedPhysicalTopology();
    PhysicalTopology::ResolvedPhysicalMonitor const* topoMon = nullptr;
    if (!monKeyW.empty())
    {
        for (auto const& m : resolved.monitors)
        {
            if (!m.localDisplayKey.empty()
                && OffHostDisconnect::Detail::DisplayKeysEqual(Util::Utf8ToWide(m.localDisplayKey), monKeyW))
            {
                topoMon = &m;
                break;
            }
        }
    }

    if (topoMon && topoMon->merged && !topoMon->activeOnLocal)
    {
        std::string const localHostId = LocalPeerHostId();
        std::string peerKey;
        for (auto const& ep : topoMon->endpointKeys)
        {
            auto parsed = PhysicalTopology::ParseEndpointKey(ep);
            if (parsed && parsed->first != localHostId)
            {
                peerKey = parsed->second;
                break;
            }
        }
        std::string const groupId = topoMon->groupId.value_or(topoMon->stableKey);
        if (!entry->isSyntheticExternal && IsEntryOnline(*entry))
        {
            // 画面在对端，本机直连在线智能屏：本机写 BLE，发 0x17 让对端在真正亮暗的屏上弹 HUD，本机不弹 HUD
            if (entry->lastKnownBacklight < 0) entry->lastKnownBacklight = clamped;
            SetBacklightForEntry(entry, clamped, false, kSliderDragDebounce);
            if (m_peerState.controlConnected)
            {
                PeerProtocol::DisplayBrightnessHud hud{};
                hud.senderHostId = localHostId;
                hud.targetDisplayKey = peerKey;
                hud.physicalGroupId = groupId;
                hud.monitorName = Util::WideToUtf8(EntryName(*entry));
                hud.percent = clamped;
                SendDisplayBrightnessHud(hud);
            }
            if (outHandledRemotely) *outHandledRemotely = true;
            return true;
        }
        if (m_peerState.controlConnected && !peerKey.empty())
        {
            PeerProtocol::DisplayBrightnessStep step{};
            step.senderHostId = localHostId;
            step.direction = 0;
            step.isRepeat = false;
            step.released = false;
            step.targetDisplayKey = peerKey;
            step.physicalGroupId = groupId;
            step.targetPercent = clamped;
            step.relayExecutionOnly = false;
            bool const sent = SendDisplayBrightnessStep(step);
            if (sent && outHandledRemotely) *outHandledRemotely = true;
            return sent;
        }
        return false;
    }

    // 归属本机：若本机无在线智能屏控制器但对端已配对该合并屏，走 0x16 relayExecutionOnly=true 借对端 BLE 调光并由对端回传 0x17 弹本机 HUD
    if (topoMon && topoMon->activeOnLocal && (entry->isSyntheticExternal || !IsEntryOnline(*entry)))
    {
        if (auto relay = FindPeerSmartRelayForMonitor(*topoMon))
        {
            PeerProtocol::DisplayBrightnessStep step{};
            step.senderHostId = LocalPeerHostId();
            step.direction = 0;
            step.isRepeat = false;
            step.released = false;
            step.targetDisplayKey = relay->second;
            step.physicalGroupId = relay->first;
            step.targetPercent = clamped;
            step.relayExecutionOnly = true;
            bool const sent = SendDisplayBrightnessStep(step);
            if (sent && outHandledRemotely) *outHandledRemotely = true;
            return sent;
        }
    }

    if (!IsEntryOnline(*entry)) return false;
    SetBacklight(value);
    return true;
}

void AppState::PublishRemoteBrightnessHud(PeerProtocol::DisplayBrightnessHud const& hud)
{
    auto dispOpt = FindLocalDisplayByKeyOrGroup(hud.targetDisplayKey, hud.physicalGroupId);
    MonitorEntry const* matchedEntry = nullptr;
    if (dispOpt.has_value())
    {
        for (auto const& mon : m_monitors)
        {
            if (mon && mon->hasPhysicalDisplay
                && OffHostDisconnect::Detail::DisplayKeysEqual(mon->physicalDisplayKey, dispOpt->stableKey))
            {
                matchedEntry = mon.get();
                break;
            }
        }
    }

    std::wstring headline = Util::Utf8ToWide(hud.monitorName);
    if (headline.empty() && matchedEntry)
    {
        headline = EntryName(*matchedEntry);
    }
    if (headline.empty() && dispOpt.has_value())
    {
        headline = !dispOpt->friendlyName.empty() ? dispOpt->friendlyName : dispOpt->gdiDeviceName;
    }
    if (headline.empty())
    {
        headline = L"显示器";
    }

    HudPayload payload;
    if (hud.holdRemainingSec.has_value())
    {
        int const rem = (std::max)(0, *hud.holdRemainingSec);
        double const prog = hud.holdProgress.value_or(rem > 0 ? 1.0 : 0.0);
        payload.mode = TrayProtocol::HudMode::HoldToScreenOff;
        payload.value = std::clamp(hud.percent, 0, 100);
        payload.max = 100;
        payload.remainingSec = rem;
        payload.progressPermille = std::clamp(static_cast<int>(std::lround(prog * 1000.0)), 0, 1000);
        payload.headline = headline;
        payload.subtitle = rem > 0
            ? (L"继续按住，" + std::to_wstring(rem) + L" 秒后关闭屏幕")
            : std::wstring(L"屏幕已关闭，按任意亮度键唤醒");
    }
    else
    {
        payload.mode = TrayProtocol::HudMode::Brightness;
        payload.value = std::clamp(hud.percent, 0, 100);
        payload.max = 100;
        payload.headline = headline;
        payload.subtitle = L"亮度";
    }
    FillHudTarget(payload, matchedEntry, dispOpt);
    m_hud = std::move(payload);
    PublishHud();
}

void AppState::NotifyUser(
    uint32_t kind,
    std::wstring const& title,
    std::wstring const& detail,
    uint32_t page)
{
    if (OnUserNotice)
    {
        OnUserNotice(kind, title, detail, page);
        return;
    }
    HudPayload hud;
    hud.mode = TrayProtocol::HudMode::InputSwitch;
    hud.headline = title;
    hud.subtitle = detail;
    m_hud = std::move(hud);
    PublishHud();
}

void AppState::SchedulePeerTopologyBrightnessSync()
{
    uint64_t const token = ++m_peerBrightnessSyncToken;
    if (!m_peerLink || !m_peerState.controlConnected) return;
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    try
    {
        std::thread([weakSelf, dispatch, token] {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            if (dispatch)
            {
                dispatch([weakSelf, token] {
                    auto self = weakSelf.lock();
                    if (!self || self->m_peerBrightnessSyncToken != token) return;
                    self->SendPeerTopologyIfConnected();
                });
            }
        }).detach();
    }
    catch (...)
    {
    }
}

void AppState::PersistAnchoredVcp60IfNeeded(std::wstring const& displayKey, uint16_t inputCode)
{
    if (displayKey.empty() || inputCode == 0u || inputCode > 0xFFu) return;
    if (SystemDisplay::SmartMonitorCatalog::IsSupportedSmartMonitor(displayKey)) return;
    bool changed = false;

    for (auto const& entry : m_monitors)
    {
        if (!entry || !entry->isSyntheticExternal) continue;
        if (!OffHostDisconnect::Detail::DisplayKeysEqual(entry->physicalDisplayKey, displayKey)) continue;
        if (entry->extPref.anchoredLocalInputCode != inputCode)
        {
            entry->extPref.anchoredLocalInputCode = inputCode;
            changed = true;
        }
        if (!entry->anchoredLocalInputSpec.has_value()
            || entry->anchoredLocalInputSpec->vcpOpcode != DdcProtocol::kVcpInputSource
            || entry->anchoredLocalInputSpec->value != inputCode)
        {
            entry->anchoredLocalInputSpec = DdcProtocol::DdcInputPortSpec::Standard(inputCode);
            changed = true;
        }
        if (changed)
        {
            RefreshDdcResolvedInputs(*entry);
            Config::UpsertExternalDisplayPref(entry->extPref);
        }
        break;
    }

    if (!changed)
    {
        std::wstring const edidW = SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(displayKey);
        auto pref = Config::LoadExternalDisplayPref(displayKey, edidW);
        if (pref.anchoredLocalInputCode != inputCode)
        {
            pref.displayKey = Util::WideToUtf8(displayKey);
            if (pref.edidHardwareId.empty()) pref.edidHardwareId = Util::WideToUtf8(edidW);
            pref.anchoredLocalInputCode = inputCode;
            Config::UpsertExternalDisplayPref(pref);
            changed = true;
        }
    }

    if (changed)
    {
        SendPeerTopologyIfConnected();
    }
}

bool AppState::IsSoftKvmRemoteFocusActive() const noexcept
{
    return m_softKvm
        && m_softKvm->CurrentState() == SoftKvm::KvmState::PooledRemoteFocus
        && m_peerState.controlConnected;
}

bool AppState::SendDisplayBrightnessStep(PeerProtocol::DisplayBrightnessStep const& step)
{
    if (!m_peerLink || !m_peerState.controlConnected) return false;
    return m_peerLink->SendControlJson(
        PeerProtocol::PeerMessageType::DisplayBrightnessStep,
        PeerProtocol::SerializeDisplayBrightnessStep(step));
}

bool AppState::SendDisplayBrightnessHud(PeerProtocol::DisplayBrightnessHud const& hud)
{
    if (!m_peerLink || !m_peerState.controlConnected) return false;
    return m_peerLink->SendControlJson(
        PeerProtocol::PeerMessageType::DisplayBrightnessHud,
        PeerProtocol::SerializeDisplayBrightnessHud(hud));
}

void AppState::HandleRemoteBrightnessKeyFromSoftKvm(int direction, bool isRepeat, bool released)
{
    if (!m_peerState.controlConnected) return;
    int const normDir = (direction > 0) ? 1 : (direction < 0 ? -1 : 0);
    if (!released && normDir == 0) return;
    PeerProtocol::DisplayBrightnessStep step{};
    step.senderHostId = LocalPeerHostId();
    step.direction = normDir;
    step.isRepeat = isRepeat;
    step.released = released;
    step.relayExecutionOnly = false;
    if (SendDisplayBrightnessStep(step))
    {
        m_activeRemoteBrightnessForwardDir = released ? 0 : normDir;
    }
}

void AppState::HandleIncomingDisplayBrightnessStep(PeerProtocol::DisplayBrightnessStep const& step)
{
    double const now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();

    // 路径 1：借道本机已配对在线智能屏执行背光写入（画面在对端，本机严禁弹 HUD，回发 0x17 给对端弹 HUD）
    if (step.relayExecutionOnly)
    {
        std::string replyTargetKey;
        std::string resolvedGroupId;
        auto smart = FindOnlineSmartEntryForGroupOrKey(
            step.physicalGroupId,
            step.targetDisplayKey,
            &replyTargetKey,
            &resolvedGroupId);
        if (!smart) return;
        if (replyTargetKey.empty()) replyTargetKey = step.targetDisplayKey;
        if (resolvedGroupId.empty()) resolvedGroupId = step.physicalGroupId;
        std::string const monNameUtf8 = Util::WideToUtf8(EntryName(*smart));

        auto sendRelayHud = [&](
            int percent,
            std::optional<int> holdRem = std::nullopt,
            std::optional<double> holdProg = std::nullopt) {
            PeerProtocol::DisplayBrightnessHud hud{};
            hud.senderHostId = LocalPeerHostId();
            hud.targetDisplayKey = replyTargetKey;
            hud.physicalGroupId = resolvedGroupId;
            hud.monitorName = monNameUtf8;
            hud.percent = std::clamp(percent, 0, 100);
            hud.holdRemainingSec = holdRem;
            hud.holdProgress = holdProg;
            SendDisplayBrightnessHud(hud);
        };

        if (step.targetPercent.has_value())
        {
            int const clamped = std::clamp(*step.targetPercent, 1, 100);
            if (smart->lastKnownBacklight < 0) smart->lastKnownBacklight = clamped;
            SetBacklightForEntry(smart, clamped, /*force=*/true, std::chrono::milliseconds(0));
            sendRelayHud(clamped);
            return;
        }
        if (step.released)
        {
            m_relayBrightnessAccelerator.Reset();
            auto action = (step.direction > 0)
                ? smart->screenOff.HandleUpReleased()
                : smart->screenOff.HandleDownReleased();
            if (action.kind == Brightness::ScreenOffActionKind::CancelHoldCountdown)
            {
                if (action.restoreHudAtOne) sendRelayHud(1);
                else sendRelayHud(static_cast<int>(std::lround(smart->backlight)), 0, 0.0);
            }
            return;
        }
        if (step.direction == 0 || smart->lastKnownBacklight < 0) return;

        Brightness::BrightnessScreenOffStateMachine::NextStepFn nextStep =
            [&](int stepDirection, bool stepRepeat) -> std::optional<int> {
                auto raw = m_relayBrightnessAccelerator.Next(stepDirection, stepRepeat, now);
                if (!raw) return std::nullopt;
                return Brightness::TierStep(*raw);
            };
        int const current = smart->isScreenOff
            ? 0
            : std::clamp(static_cast<int>(std::lround(smart->backlight)), 0, 100);
        auto action = (step.direction > 0)
            ? smart->screenOff.HandleUpPressed(step.isRepeat, current, nextStep)
            : smart->screenOff.HandleDownPressed(step.isRepeat, current, nextStep);
        switch (action.kind)
        {
        case Brightness::ScreenOffActionKind::SetBacklight:
        {
            bool const wasScreenOff = smart->isScreenOff;
            SyncScreenOffFlag(*smart);
            SetBacklightForEntry(smart, action.backlight, /*force=*/true,
                wasScreenOff ? std::chrono::milliseconds(0) : kBacklightWriteDebounce);
            sendRelayHud(action.backlight);
            break;
        }
        case Brightness::ScreenOffActionKind::StartHoldCountdown:
        case Brightness::ScreenOffActionKind::UpdateHoldCountdown:
            sendRelayHud(static_cast<int>(std::lround(smart->backlight)), action.remainingSeconds, action.progress);
            break;
        case Brightness::ScreenOffActionKind::CancelHoldCountdown:
            if (action.restoreHudAtOne) sendRelayHud(1);
            else sendRelayHud(static_cast<int>(std::lround(smart->backlight)), 0, 0.0);
            break;
        case Brightness::ScreenOffActionKind::EnterScreenOff:
            SyncScreenOffFlag(*smart);
            SetBacklightForEntry(smart, 0, /*force=*/true, std::chrono::milliseconds(0));
            sendRelayHud(0, 0, 0.0);
            break;
        case Brightness::ScreenOffActionKind::None:
        default:
            break;
        }
        return;
    }

    // 路径 2：画面归属本机 Windows（对端光标在 Windows 某块屏 / 对端滑块调 Windows 屏）
    bool const isCursorDirected = step.targetDisplayKey.empty() && step.physicalGroupId.empty();
    if (step.released && isCursorDirected)
    {
        m_remoteBrightnessAccelerator.Reset();
        for (auto const& entry : m_monitors)
        {
            if (!entry) continue;
            auto action = (step.direction > 0)
                ? entry->screenOff.HandleUpReleased()
                : entry->screenOff.HandleDownReleased();
            ApplyScreenOffAction(entry, action, std::nullopt);
        }
        if (auto cursorDisp = SystemDisplay::DisplayAtCursor(); cursorDisp.has_value() && !cursorDisp->isBuiltin)
        {
            bool hasLocalSmart = false;
            for (auto const& mon : m_monitors)
            {
                if (!mon || mon->isSyntheticExternal) continue;
                if ((OffHostDisconnect::Detail::DisplayKeysEqual(mon->physicalDisplayKey, cursorDisp->stableKey)
                        || OffHostDisconnect::Detail::DisplayKeysEqual(mon->pinnedDisplayKey, cursorDisp->stableKey)
                        || OffHostDisconnect::Detail::DisplayKeysEqual(mon->profile.linkedDisplayKey, cursorDisp->stableKey))
                    && IsEntryOnline(*mon))
                {
                    hasLocalSmart = true;
                    break;
                }
            }
            if (!hasLocalSmart)
            {
                auto const resolvedTopo = BuildResolvedPhysicalTopology();
                for (auto const& mon : resolvedTopo.monitors)
                {
                    if (!mon.localDisplayKey.empty()
                        && OffHostDisconnect::Detail::DisplayKeysEqual(
                            Util::Utf8ToWide(mon.localDisplayKey), cursorDisp->stableKey))
                    {
                        if (mon.activeOnLocal)
                        {
                            if (auto relay = FindPeerSmartRelayForMonitor(mon))
                            {
                                PeerProtocol::DisplayBrightnessStep relayStep{};
                                relayStep.senderHostId = LocalPeerHostId();
                                relayStep.direction = step.direction;
                                relayStep.isRepeat = false;
                                relayStep.released = true;
                                relayStep.targetDisplayKey = relay->second;
                                relayStep.physicalGroupId = relay->first;
                                relayStep.relayExecutionOnly = true;
                                (void)SendDisplayBrightnessStep(relayStep);
                            }
                        }
                        break;
                    }
                }
            }
        }
        return;
    }

    std::optional<SystemDisplay::DisplayInfo> targetDisp;
    if (!isCursorDirected)
    {
        targetDisp = FindLocalDisplayByKeyOrGroup(step.targetDisplayKey, step.physicalGroupId);
    }
    else
    {
        targetDisp = SystemDisplay::DisplayAtCursor();
    }
    if (!targetDisp.has_value()) return;

    // 校验 PhysicalTopology 归属（合并屏归属对端时拒绝本机误调）
    std::optional<PhysicalTopology::ResolvedPhysicalMonitor> matchedTopoMon;
    if (!targetDisp->isBuiltin)
    {
        auto const resolvedTopo = BuildResolvedPhysicalTopology();
        for (auto const& mon : resolvedTopo.monitors)
        {
            if (!mon.localDisplayKey.empty()
                && OffHostDisconnect::Detail::DisplayKeysEqual(
                    Util::Utf8ToWide(mon.localDisplayKey), targetDisp->stableKey))
            {
                if (mon.merged && !mon.activeOnLocal)
                {
                    return;
                }
                matchedTopoMon = mon;
                break;
            }
        }
    }

    if (targetDisp->isBuiltin)
    {
        if (step.released)
        {
            m_remoteBrightnessAccelerator.Reset();
            return;
        }
        if (step.targetPercent.has_value())
        {
            int const nextPct = std::clamp(*step.targetPercent, 1, 100);
            SetBuiltinBrightness(nextPct);
            PublishBuiltinBrightnessHud(nextPct, targetDisp);
            return;
        }
        if (step.direction != 0)
        {
            auto raw = m_remoteBrightnessAccelerator.Next(step.direction, step.isRepeat, now);
            if (!raw) return;
            int const delta = Brightness::TierStep(*raw) * (step.direction > 0 ? 1 : -1);
            int const nextPct = std::clamp(m_builtinBrightness + delta, 1, 100);
            SetBuiltinBrightness(nextPct);
            PublishBuiltinBrightnessHud(nextPct, targetDisp);
        }
        return;
    }

    // 2b. 匹配该外接屏对应的本机已配对在线智能屏（Tier 1）
    std::shared_ptr<MonitorEntry> matchedEntry;
    for (auto const& mon : m_monitors)
    {
        if (!mon || mon->isSyntheticExternal) continue;
        if ((OffHostDisconnect::Detail::DisplayKeysEqual(mon->physicalDisplayKey, targetDisp->stableKey)
                || OffHostDisconnect::Detail::DisplayKeysEqual(mon->pinnedDisplayKey, targetDisp->stableKey)
                || OffHostDisconnect::Detail::DisplayKeysEqual(mon->profile.linkedDisplayKey, targetDisp->stableKey))
            && IsEntryOnline(*mon))
        {
            matchedEntry = mon;
            break;
        }
    }

    // 2c. 合并屏归属本机，本机无在线智能屏控制器但对端有已配对在线智能屏 -> 借道对端 BLE/ADB 中继（单跳 relayExecutionOnly=true，零回环）
    if (!matchedEntry && matchedTopoMon.has_value() && matchedTopoMon->activeOnLocal)
    {
        if (auto relay = FindPeerSmartRelayForMonitor(*matchedTopoMon))
        {
            PeerProtocol::DisplayBrightnessStep relayStep{};
            relayStep.senderHostId = LocalPeerHostId();
            relayStep.direction = step.direction;
            relayStep.isRepeat = step.isRepeat;
            relayStep.released = step.released;
            relayStep.targetDisplayKey = relay->second;
            relayStep.physicalGroupId = relay->first;
            relayStep.targetPercent = step.targetPercent;
            relayStep.relayExecutionOnly = true;
            (void)SendDisplayBrightnessStep(relayStep);
            return;
        }
    }

    // 2d. 其次回退本机合成外接屏控制器（Tier 2 DDC / Tier 3 Gamma / Tier 4 Alpha）
    if (!matchedEntry)
    {
        for (auto const& mon : m_monitors)
        {
            if (!mon || !mon->isSyntheticExternal) continue;
            if (OffHostDisconnect::Detail::DisplayKeysEqual(mon->physicalDisplayKey, targetDisp->stableKey))
            {
                matchedEntry = mon;
                break;
            }
        }
    }
    if (!matchedEntry || !IsEntryOnline(*matchedEntry)) return;

    if (step.targetPercent.has_value())
    {
        int const clamped = std::clamp(*step.targetPercent, 1, 100);
        if (matchedEntry->lastKnownBacklight < 0) matchedEntry->lastKnownBacklight = clamped;
        SetBacklightForEntry(
            matchedEntry,
            clamped,
            /*force=*/false,
            matchedEntry->isSyntheticExternal ? std::chrono::milliseconds(0) : kSliderDragDebounce);
        PublishBrightnessHud(matchedEntry, clamped, targetDisp);
        return;
    }
    if (step.released)
    {
        m_remoteBrightnessAccelerator.Reset();
        auto action = (step.direction > 0)
            ? matchedEntry->screenOff.HandleUpReleased()
            : matchedEntry->screenOff.HandleDownReleased();
        ApplyScreenOffAction(matchedEntry, action, targetDisp);
        return;
    }
    if (step.direction == 0 || matchedEntry->lastKnownBacklight < 0) return;

    Brightness::BrightnessScreenOffStateMachine::NextStepFn nextStep =
        [&](int stepDirection, bool stepRepeat) -> std::optional<int> {
            auto raw = m_remoteBrightnessAccelerator.Next(stepDirection, stepRepeat, now);
            if (!raw) return std::nullopt;
            return Brightness::TierStep(*raw);
        };
    int const current = matchedEntry->isScreenOff
        ? 0
        : std::clamp(static_cast<int>(std::lround(matchedEntry->backlight)), 0, 100);
    auto action = (step.direction > 0)
        ? matchedEntry->screenOff.HandleUpPressed(step.isRepeat, current, nextStep)
        : matchedEntry->screenOff.HandleDownPressed(step.isRepeat, current, nextStep);
    ApplyScreenOffAction(matchedEntry, action, targetDisp);
}

void AppState::HandleIncomingDisplayBrightnessHud(PeerProtocol::DisplayBrightnessHud const& hud)
{
    PublishRemoteBrightnessHud(hud);
}

bool AppState::HandleTopologyLight(std::string const& topoMonitorKey, int value)
{
    if (topoMonitorKey.empty() || value < 0 || value > 100) return false;
    int const clamped = std::clamp(value, 1, 100);
    auto const resolved = BuildResolvedPhysicalTopology();
    PhysicalTopology::ResolvedPhysicalMonitor const* targetMon = nullptr;
    for (auto const& m : resolved.monitors)
    {
        if (m.stableKey == topoMonitorKey)
        {
            targetMon = &m;
            break;
        }
    }
    if (!targetMon) return false;

    std::string const localHostId = LocalPeerHostId();
    std::string peerDisplayKey;
    for (auto const& ep : targetMon->endpointKeys)
    {
        auto parsed = PhysicalTopology::ParseEndpointKey(ep);
        if (parsed && parsed->first != localHostId)
        {
            peerDisplayKey = parsed->second;
            break;
        }
    }
    std::string const groupId = targetMon->groupId.value_or(targetMon->stableKey);

    if (targetMon->activeOnLocal)
    {
        if (targetMon->builtin)
        {
            SetBuiltinBrightness(clamped);
            PublishBuiltinBrightnessHud(clamped);
            return true;
        }
        auto dispOpt = FindLocalDisplayByKeyOrGroup(targetMon->localDisplayKey, groupId);
        std::shared_ptr<MonitorEntry> smartEntry;
        std::shared_ptr<MonitorEntry> synthEntry;
        std::wstring const localKeyW = Util::Utf8ToWide(targetMon->localDisplayKey);
        for (auto const& mon : m_monitors)
        {
            if (!mon) continue;
            bool const matched = !localKeyW.empty()
                && (OffHostDisconnect::Detail::DisplayKeysEqual(mon->physicalDisplayKey, localKeyW)
                    || OffHostDisconnect::Detail::DisplayKeysEqual(mon->pinnedDisplayKey, localKeyW)
                    || OffHostDisconnect::Detail::DisplayKeysEqual(mon->profile.linkedDisplayKey, localKeyW));
            if (!matched) continue;
            if (!mon->isSyntheticExternal && IsEntryOnline(*mon) && !smartEntry)
            {
                smartEntry = mon;
            }
            else if (mon->isSyntheticExternal && IsEntryOnline(*mon) && !synthEntry)
            {
                synthEntry = mon;
            }
        }
        if (smartEntry)
        {
            if (smartEntry->lastKnownBacklight < 0) smartEntry->lastKnownBacklight = clamped;
            SetBacklightForEntry(smartEntry, clamped, false, kSliderDragDebounce);
            PublishBrightnessHud(smartEntry, clamped, dispOpt);
            return true;
        }
        if (auto relay = FindPeerSmartRelayForMonitor(*targetMon))
        {
            PeerProtocol::DisplayBrightnessStep step{};
            step.senderHostId = localHostId;
            step.direction = 0;
            step.isRepeat = false;
            step.released = false;
            step.targetDisplayKey = relay->second;
            step.physicalGroupId = relay->first;
            step.targetPercent = clamped;
            step.relayExecutionOnly = true;
            return SendDisplayBrightnessStep(step);
        }
        if (synthEntry)
        {
            SetBacklightForEntry(synthEntry, clamped, false, std::chrono::milliseconds(0));
            PublishBrightnessHud(synthEntry, clamped, dispOpt);
            return true;
        }
        return false;
    }

    // 画面当前归属对端（!activeOnLocal）：
    // 1. 若本机直连该物理屏的在线智能屏 -> 本机写 BLE，发 0x17 让对端在真正变亮的屏上弹 HUD（本机不弹 HUD）
    if (auto smart = FindOnlineSmartEntryForGroupOrKey(groupId, peerDisplayKey))
    {
        if (smart->lastKnownBacklight < 0) smart->lastKnownBacklight = clamped;
        SetBacklightForEntry(smart, clamped, false, kSliderDragDebounce);
        if (m_peerState.controlConnected)
        {
            PeerProtocol::DisplayBrightnessHud hud{};
            hud.senderHostId = localHostId;
            hud.targetDisplayKey = peerDisplayKey;
            hud.physicalGroupId = groupId;
            hud.monitorName = Util::WideToUtf8(EntryName(*smart));
            hud.percent = clamped;
            SendDisplayBrightnessHud(hud);
        }
        return true;
    }

    // 2. 否则发 0x16 DisplayBrightnessStep(targetPercent = value) 由对端调亮并弹对端 HUD
    if (m_peerState.controlConnected && !peerDisplayKey.empty())
    {
        PeerProtocol::DisplayBrightnessStep step{};
        step.senderHostId = localHostId;
        step.direction = 0;
        step.isRepeat = false;
        step.released = false;
        step.targetDisplayKey = peerDisplayKey;
        step.physicalGroupId = groupId;
        step.targetPercent = clamped;
        step.relayExecutionOnly = false;
        return SendDisplayBrightnessStep(step);
    }
    return false;
}

void AppState::PublishHoldHud(
    std::shared_ptr<MonitorEntry> const& entry,
    int remainingSec,
    double progress,
    std::optional<SystemDisplay::DisplayInfo> const& display)
{
    HudPayload hud;
    hud.mode = TrayProtocol::HudMode::HoldToScreenOff;
    hud.value = static_cast<int>(std::lround(entry->backlight));
    hud.max = 100;
    hud.remainingSec = std::max(0, remainingSec);
    hud.progressPermille = std::clamp(static_cast<int>(std::lround(progress * 1000.0)), 0, 1000);
    hud.headline = EntryName(*entry);
    hud.subtitle = remainingSec > 0
        ? L"继续按住，" + std::to_wstring(remainingSec) + L" 秒后关闭屏幕"
        : std::wstring(L"屏幕已关闭，按任意亮度键唤醒");
    FillHudTarget(hud, entry.get(), display);
    m_hud = std::move(hud);
    PublishHud();
}

void AppState::PublishInputSwitchHud(
    std::shared_ptr<MonitorEntry> const& entry,
    std::wstring const& headline,
    std::wstring const& badge,
    std::optional<SystemDisplay::DisplayInfo> const& display)
{
    HudPayload hud;
    hud.mode = TrayProtocol::HudMode::InputSwitch;
    hud.headline = headline;
    FillHudTarget(hud, entry.get(), display);
    if (!badge.empty()) hud.badge = badge;
    m_hud = std::move(hud);
    PublishHud();
}

void AppState::PublishDisplayIdentify(
    SystemDisplay::DisplayInfo const& display,
    std::wstring const& headline,
    std::wstring const& subtitle)
{
    HudPayload hud;
    hud.mode = TrayProtocol::HudMode::DisplayIdentify;
    hud.headline = headline;
    hud.subtitle = subtitle;
    FillHudTarget(hud, nullptr, std::optional<SystemDisplay::DisplayInfo>(display));
    m_hud = std::move(hud);
    PublishHud();
}

// MARK: - 全局热键：切源与亮度 / 3 秒长按软熄屏

void AppState::HandleInputHotkey(Hotkeys::HotkeyAction /*action*/)
{
    // 全局切源快捷键已取消，保留空实现以维持内部接口兼容
    return;
}

void AppState::HandleBrightnessKeyDown(int direction, bool isRepeat)
{
    // Soft KVM PooledRemoteFocus 守卫：光标在对端时严禁误调本机屏，转为 0x16 DisplayBrightnessStep 发给对端
    if (IsSoftKvmRemoteFocusActive())
    {
        int const normDir = direction > 0 ? 1 : -1;
        PeerProtocol::DisplayBrightnessStep step{};
        step.senderHostId = LocalPeerHostId();
        step.direction = normDir;
        step.isRepeat = isRepeat;
        step.released = false;
        step.relayExecutionOnly = false;
        if (SendDisplayBrightnessStep(step))
        {
            m_activeRemoteBrightnessForwardDir = normDir;
        }
        return;
    }

    // 首次按下实时查询鼠标所在屏幕；连发期间复用缓存拓扑，避免每个 repeat 都重新枚举显示配置
    auto route = ResolveBrightnessTarget(!isRepeat);
    if (route.passThrough) return;

    double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();

    if (route.targetBuiltin)
    {
        auto raw = m_brightnessAccelerator.Next(direction, isRepeat, now);
        if (!raw) return;
        int const stepPct = Brightness::TierStep(*raw);
        int const nextPct = std::clamp(m_builtinBrightness + (direction > 0 ? stepPct : -stepPct), 1, 100);
        SetBuiltinBrightness(nextPct);
        PublishBuiltinBrightnessHud(nextPct, route.display);
        return;
    }

    if (route.peerSmartRelay)
    {
        PeerProtocol::DisplayBrightnessStep step{};
        step.senderHostId = LocalPeerHostId();
        step.direction = direction > 0 ? 1 : -1;
        step.isRepeat = isRepeat;
        step.released = false;
        step.targetDisplayKey = route.peerSmartDisplayKey;
        step.physicalGroupId = route.peerSmartGroupId;
        step.relayExecutionOnly = true;
        if (SendDisplayBrightnessStep(step))
        {
            m_activePeerSmartRelayTarget = std::make_pair(route.peerSmartGroupId, route.peerSmartDisplayKey);
        }
        return;
    }

    if (route.entries.empty()) return;

    // 多目标时同一次按键只推进一次加速器，保证各显示器步进一致
    std::optional<std::optional<int>> cachedStep;
    Brightness::BrightnessScreenOffStateMachine::NextStepFn nextStep =
        [&](int stepDirection, bool stepRepeat) -> std::optional<int> {
            if (!cachedStep)
            {
                auto raw = m_brightnessAccelerator.Next(stepDirection, stepRepeat, now);
                std::optional<int> tier;
                if (raw) tier = Brightness::TierStep(*raw);
                cachedStep.emplace(tier);
            }
            return *cachedStep;
        };

    for (auto const& entry : route.entries)
    {
        if (!IsEntryOnline(*entry) || entry->lastKnownBacklight < 0) continue;

        int current = entry->isScreenOff
            ? 0
            : std::clamp(static_cast<int>(std::lround(entry->backlight)), 0, 100);
        auto action = direction > 0
            ? entry->screenOff.HandleUpPressed(isRepeat, current, nextStep)
            : entry->screenOff.HandleDownPressed(isRepeat, current, nextStep);
        ApplyScreenOffAction(entry, action, route.display);
    }
}

void AppState::HandleBrightnessKeyUp(int direction)
{
    m_brightnessAccelerator.Reset();
    if (IsSoftKvmRemoteFocusActive() || m_activeRemoteBrightnessForwardDir != 0)
    {
        int const normDir = direction > 0 ? 1 : -1;
        PeerProtocol::DisplayBrightnessStep step{};
        step.senderHostId = LocalPeerHostId();
        step.direction = normDir;
        step.isRepeat = false;
        step.released = true;
        step.relayExecutionOnly = false;
        SendDisplayBrightnessStep(step);
        m_activeRemoteBrightnessForwardDir = 0;
        return;
    }
    if (m_activePeerSmartRelayTarget.has_value())
    {
        PeerProtocol::DisplayBrightnessStep step{};
        step.senderHostId = LocalPeerHostId();
        step.direction = direction > 0 ? 1 : -1;
        step.isRepeat = false;
        step.released = true;
        step.targetDisplayKey = m_activePeerSmartRelayTarget->second;
        step.physicalGroupId = m_activePeerSmartRelayTarget->first;
        step.relayExecutionOnly = true;
        SendDisplayBrightnessStep(step);
        m_activePeerSmartRelayTarget.reset();
        return;
    }
    for (auto const& entry : m_monitors)
    {
        auto action = direction > 0 ? entry->screenOff.HandleUpReleased() : entry->screenOff.HandleDownReleased();
        ApplyScreenOffAction(entry, action, std::nullopt);
    }
}

void AppState::HandleBrightnessHoldPoll(uint64_t elapsedMs)
{
    int elapsed = static_cast<int>(std::min<uint64_t>(elapsedMs, 1000000ull));
    for (auto const& entry : m_monitors)
    {
        if (!entry->screenOff.IsHoldingForScreenOff()) continue;
        ApplyScreenOffAction(entry, entry->screenOff.Tick(elapsed), std::nullopt);
    }
}

void AppState::ApplyScreenOffAction(
    std::shared_ptr<MonitorEntry> const& entry,
    Brightness::ScreenOffAction const& action,
    std::optional<SystemDisplay::DisplayInfo> const& display)
{
    using Brightness::ScreenOffActionKind;
    switch (action.kind)
    {
    case ScreenOffActionKind::None:
        return;

    case ScreenOffActionKind::SetBacklight:
    {
        bool wasScreenOff = entry->isScreenOff;
        // 状态机已清除熄屏态（亮度键唤醒）：同步标记并还原 Gamma
        SyncScreenOffFlag(*entry);
        // 熄屏态唤醒立即落地；连按调光走 250ms 尾次合并
        SetBacklightForEntry(entry, action.backlight, true,
            wasScreenOff ? std::chrono::milliseconds(0) : kBacklightWriteDebounce);
        if (action.showHud) PublishBrightnessHud(entry, action.backlight, display);
        return;
    }

    case ScreenOffActionKind::StartHoldCountdown:
    case ScreenOffActionKind::UpdateHoldCountdown:
        PublishHoldHud(entry, action.remainingSeconds, action.progress, display);
        return;

    case ScreenOffActionKind::CancelHoldCountdown:
        if (action.restoreHudAtOne)
        {
            PublishBrightnessHud(entry, 1, display);
        }
        else
        {
            // 在 > 1% 时提前松手取消倒计时：剩余秒数 0 会令 HUD 立即收起，彻底清除置顶倒计时残留
            PublishHoldHud(entry, 0, 0.0, display);
        }
        return;

    case ScreenOffActionKind::EnterScreenOff:
    {
        SyncScreenOffFlag(*entry);
        SetBacklightForEntry(entry, 0, true, {});
        std::wstring liveGdi = entry->isSyntheticExternal
            ? entry->gdiDeviceName
            : ResolveLiveGdiDeviceName(*entry);
        if (!liveGdi.empty())
        {
            entry->gdiDeviceName = liveGdi;
            bool const preferAlpha = (entry->controlTier == SystemDisplay::DisplayControlTier::Tier4AlphaOverlay)
                || entry->forceAlphaOverlay
                || SystemDisplay::IsDisplayAdvancedColorEnabled(liveGdi);
            if (preferAlpha || !SystemDisplay::GammaBlanker::Instance().Blank(liveGdi))
            {
                AlphaDimmingOverlay::OverlayManager::Instance().Blank(liveGdi);
            }
        }
        MiDisplay::AppLogger::Shared().Info("Soft screen-off entered", MiDisplay::LogCategory::DisplayPower);
        PublishHoldHud(entry, 0, 0.0, display);
        return;
    }
    }
}

// MARK: - 端口-主机 OS 租约同步（Choice B 粘性归属）

void AppState::RefreshInactiveAvailableDisplays()
{
    bool queryOk = false;
    int32_t lastStatus = 0;
    auto list = SystemDisplay::QueryInactiveAvailableDisplays(&queryOk, &lastStatus);
    m_lastInactiveDisplayQueryOk = queryOk;
    m_lastInactiveDisplayQueryStatus = lastStatus;
    if (queryOk)
    {
        m_inactiveAvailableDisplays = std::move(list);
    }
}

bool AppState::ShouldRetainInactiveDisplay(SystemDisplay::InactiveAvailableDisplay const& inact) const
{
    if (inact.isBuiltin || inact.stableKey.empty())
    {
        return false;
    }
    if (SystemDisplay::CcdSoftDisconnectManager::Instance().IsSoftDisconnected(inact.stableKey))
    {
        return true;
    }
    for (auto const& k : m_manualSoftDisconnectedKeys)
    {
        if (OffHostDisconnect::Detail::DisplayKeysEqual(k, inact.stableKey))
        {
            return true;
        }
    }
    if (inact.activeInDatabase)
    {
        return true;
    }

    std::string const localHostId = LocalPeerHostId();
    auto matchesLocalEndpoint = [&](std::string_view ep) -> bool {
        auto parsed = PhysicalTopology::ParseEndpointKey(ep);
        if (!parsed.has_value())
        {
            return false;
        }
        if (!localHostId.empty() && parsed->first != localHostId)
        {
            return false;
        }
        return OffHostDisconnect::Detail::DisplayKeysEqual(
            Util::Utf8ToWide(parsed->second),
            inact.stableKey);
    };
    auto matchesLocalPort = [&](PeerProtocol::PhysicalPortEntry const& port) -> bool {
        if (!port.endpointKey.has_value() || port.endpointKey->empty())
        {
            return false;
        }
        if (matchesLocalEndpoint(*port.endpointKey))
        {
            return true;
        }
        if (port.hostId.has_value() && (localHostId.empty() || *port.hostId == localHostId))
        {
            return OffHostDisconnect::Detail::DisplayKeysEqual(
                Util::Utf8ToWide(*port.endpointKey),
                inact.stableKey);
        }
        return false;
    };

    for (auto const& group : m_physicalTopology.mergedGroups)
    {
        for (auto const& ep : group.endpointKeys)
        {
            if (matchesLocalEndpoint(ep))
            {
                return true;
            }
        }
        for (auto const& port : group.ports)
        {
            if (matchesLocalPort(port))
            {
                return true;
            }
        }
    }
    for (auto const& ov : m_physicalTopology.standaloneOverrides)
    {
        if (matchesLocalEndpoint(ov.endpointKey))
        {
            return true;
        }
        for (auto const& port : ov.ports)
        {
            if (matchesLocalPort(port))
            {
                return true;
            }
        }
    }
    for (auto const& mon : m_monitors)
    {
        if (!mon->isSyntheticExternal
            && !mon->profile.linkedDisplayKey.empty()
            && OffHostDisconnect::Detail::DisplayKeysEqual(mon->profile.linkedDisplayKey, inact.stableKey))
        {
            return true;
        }
    }
    return false;
}

SystemDisplay::InactiveAvailableDisplay const* AppState::FindMatchedInactiveDisplay(MonitorEntry const& entry) const
{
    if (entry.isSyntheticExternal || entry.profile.linkedDisplayKey.empty())
    {
        return nullptr;
    }
    for (auto const& d : m_inactiveAvailableDisplays)
    {
        if (d.isSmartMonitor && OffHostDisconnect::Detail::DisplayKeysEqual(d.stableKey, entry.profile.linkedDisplayKey))
        {
            return &d;
        }
    }
    return nullptr;
}

std::vector<PeerProtocol::PeerSmartPortClaim> AppState::FindPeerSmartPortClaimsForEntry(MonitorEntry const& entry) const
{
    std::vector<PeerProtocol::PeerSmartPortClaim> out;
    if (entry.isSyntheticExternal || !m_peerState.controlConnected || !m_peerTopology.has_value())
    {
        return out;
    }
    auto normLocalId = BleProtocol::NormalizeDeviceId(entry.profile.bleDeviceId);
    if (!normLocalId.has_value() || normLocalId->empty())
    {
        return out;
    }
    for (auto const& claim : m_peerTopology->smartPortClaims)
    {
        auto normClaimId = BleProtocol::NormalizeDeviceId(claim.smartMonitorId);
        if (!normClaimId.has_value() || *normClaimId != *normLocalId) continue;
        if (!BleProtocol::IsValidSourceId(claim.port)) continue;
        out.push_back(claim);
    }
    return out;
}

std::string AppState::PeerSyntheticPortHostToken() const
{
    std::string peerHostId = m_peerTopology.has_value() ? m_peerTopology->hostId : std::string{};
    if (peerHostId.empty())
    {
        peerHostId = m_peerState.peerHostId;
    }
    return PeerProtocol::MakePeerSyntheticPortHostId(peerHostId);
}

void AppState::RefreshEntryPeerClaimedPorts(MonitorEntry& entry) const
{
    entry.peerClaimedPorts.clear();
    for (auto const& claim : FindPeerSmartPortClaimsForEntry(entry))
    {
        if (BleProtocol::IsValidSourceId(claim.port))
        {
            entry.peerClaimedPorts.insert(claim.port);
        }
    }
}

std::unordered_set<int> AppState::CollectOtherHostOccupiedPorts(
    std::vector<PortHostSync::PortHostLease> const& existingLeases,
    std::vector<PeerProtocol::PeerSmartPortClaim> const& peerClaims,
    std::unordered_map<int, BleProtocol::ConnectedHostOS> const& rawPortHosts) const
{
    std::unordered_set<int> otherHostOccupied;
    auto const normLocalHost = BleProtocol::NormalizeHostId(m_hostId);
    for (auto const& lease : existingLeases)
    {
        if (!BleProtocol::IsValidSourceId(lease.source) || lease.os == BleProtocol::ConnectedHostOS::None) continue;
        auto const normLeaseHost = BleProtocol::NormalizeHostId(lease.hostId);
        bool const isOwn = (!lease.hostId.empty() && lease.hostId == m_hostId)
            || (normLocalHost && normLeaseHost && *normLeaseHost == *normLocalHost);
        if (!isOwn)
        {
            otherHostOccupied.insert(lease.source);
        }
    }
    for (auto const& claim : peerClaims)
    {
        if (BleProtocol::IsValidSourceId(claim.port))
        {
            otherHostOccupied.insert(claim.port);
        }
    }
    for (auto const& [port, os] : rawPortHosts)
    {
        if (!BleProtocol::IsValidSourceId(port) || os == BleProtocol::ConnectedHostOS::None) continue;
        if (os != BleProtocol::ConnectedHostOS::Win)
        {
            otherHostOccupied.insert(port);
        }
    }
    return otherHostOccupied;
}

std::unordered_set<int> AppState::CollectOtherHostOccupiedPorts(MonitorEntry const& entry) const
{
    auto occupied = CollectOtherHostOccupiedPorts(
        entry.blePortLeases,
        FindPeerSmartPortClaimsForEntry(entry),
        entry.rawPortHosts);
    if (m_peerState.controlConnected && m_peerTopology.has_value())
    {
        for (int p : entry.peerClaimedPorts)
        {
            if (BleProtocol::IsValidSourceId(p))
            {
                occupied.insert(p);
            }
        }
    }
    return occupied;
}

std::optional<int> AppState::ResolveTrustedInactiveLocalPort(
    MonitorEntry const& entry,
    SystemDisplay::InactiveAvailableDisplay const& inactive,
    std::vector<int> const& supportedPorts,
    std::unordered_set<int> const& otherHostOccupied) const
{
    if (entry.isSyntheticExternal || entry.hasPhysicalDisplay || entry.isAutoSoftDisconnected)
    {
        return std::nullopt;
    }

    auto isSupported = [&](int port) {
        return std::find(supportedPorts.begin(), supportedPorts.end(), port) != supportedPorts.end();
    };

    // 条件 1：lastKnownLocalPort 合法、在 supportedPorts 内、未被其他主机占用，
    // 且匹配 inactive.transportFamily（或 DP->HDMI 转接线有效回退）
    if (entry.profile.lastKnownLocalPort.has_value())
    {
        int const p = *entry.profile.lastKnownLocalPort;
        bool const dpFallbackAllowed =
            (inactive.transportFamily == SystemDisplay::DisplayTransportFamily::Dp) && (p == 23 || p == 24);
        if (BleProtocol::IsValidSourceId(p)
            && isSupported(p)
            && !otherHostOccupied.contains(p)
            && (PortHostSync::MatchesTransportFamily(p, inactive.transportFamily) || dpFallbackAllowed))
        {
            return p;
        }
    }

    // 条件 2：非 Unknown 传输族，且 CandidatesForTransport(family) ∩ supportedPorts 精确只有 1 个候选端口
    // （如 Redmi 27U 唯一 DP 口 29）且未被其他主机占用；双 HDMI {23, 24} 或 Unknown 绝不从 currentSource 盲猜。
    if (inactive.transportFamily != SystemDisplay::DisplayTransportFamily::Unknown)
    {
        std::vector<int> transportSupported;
        for (int candidate : PortHostSync::CandidatesForTransport(inactive.transportFamily))
        {
            if (isSupported(candidate))
            {
                transportSupported.push_back(candidate);
            }
        }
        if (transportSupported.size() == 1 && !otherHostOccupied.contains(transportSupported.front()))
        {
            return transportSupported.front();
        }
    }
    return std::nullopt;
}

std::unordered_map<int, BleProtocol::ConnectedHostOS> AppState::ApplyPeerClaimsOverlayToPortHosts(
    MonitorEntry const& entry,
    std::unordered_map<int, BleProtocol::ConnectedHostOS> baseMap) const
{
    auto const claims = FindPeerSmartPortClaimsForEntry(entry);
    for (auto const& claim : claims)
    {
        if (!BleProtocol::IsValidSourceId(claim.port)) continue;
        if (entry.lockedLocalPort.has_value() && *entry.lockedLocalPort == claim.port) continue;
        if (baseMap.contains(claim.port)) continue;
        auto osOpt = BleProtocol::ParseHostOs(PeerProtocol::NormalizePortClaimHostOs(claim.hostOs));
        if (!osOpt || *osOpt == BleProtocol::ConnectedHostOS::None) continue;
        baseMap.emplace(claim.port, *osOpt);
    }
    return baseMap;
}

void AppState::PersistLastKnownLocalPortIfChanged(MonitorEntry& entry)
{
    if (entry.isSyntheticExternal || !entry.hasPhysicalDisplay) return;
    if (!entry.lockedLocalPort.has_value() || !BleProtocol::IsValidSourceId(*entry.lockedLocalPort)) return;
    if (entry.profile.lastKnownLocalPort == entry.lockedLocalPort) return;

    entry.profile.lastKnownLocalPort = entry.lockedLocalPort;
    auto persisted = Config::LoadMonitors();
    bool updated = false;
    for (auto& p : persisted)
    {
        if (p.id == entry.profile.id)
        {
            if (p.lastKnownLocalPort != entry.lockedLocalPort)
            {
                p.lastKnownLocalPort = entry.lockedLocalPort;
                updated = true;
            }
            break;
        }
    }
    if (updated)
    {
        Config::SaveMonitors(persisted);
    }
}

void AppState::UpdateRuntimeDiagnosticSummary() const
{
    size_t softDisconnectedCount = 0;
    for (auto const& e : m_monitors)
    {
        if (!e->isSyntheticExternal && e->isAutoSoftDisconnected)
        {
            ++softDisconnectedCount;
        }
    }
    size_t const ccdTrackedCount = SystemDisplay::CcdSoftDisconnectManager::Instance().TrackedCount();
    uint64_t const nowMs = MonotonicNowMs();
    uint64_t const wakeGraceRemainingMs =
        (nowMs < m_wakeUnplugGraceUntilMs) ? (m_wakeUnplugGraceUntilMs - nowMs) : 0ULL;

    char const* kvmBackendTag = "uninitialized";
    if (m_softKvm)
    {
        kvmBackendTag = (m_softKvm->ActiveBackend() == MiDisplay::Synergy::KvmEngineBackend::RustCoreV3)
            ? "rustCoreV3"
            : "legacy";
    }
    std::ostringstream oss;
    oss << "KvmBackend: " << kvmBackendTag
        << " | OffHostAutoDisconnect: " << (m_offHostAutoDisconnectEnabled ? "on" : "off")
        << " | SoftDisconnectedCount: " << softDisconnectedCount
        << " | CcdTrackedCount: " << ccdTrackedCount
        << " | SystemSuspended: " << (m_systemSuspended ? 1 : 0)
        << " | WakeGraceRemainingMs: " << wakeGraceRemainingMs << "\n";
    oss << "Displays: active=" << m_displays.size()
        << " inactiveAvailable=" << m_inactiveAvailableDisplays.size()
        << " (queryOk=" << (m_lastInactiveDisplayQueryOk ? 1 : 0)
        << ", status=" << m_lastInactiveDisplayQueryStatus << ")"
        << " | PeerLink: connected=" << (m_peerState.controlConnected ? 1 : 0)
        << " symV2=" << (m_peerState.peerSupportsSymmetricV2 ? 1 : 0)
        << " clockSynced=" << (m_peerState.clockSynchronized ? 1 : 0)
        << " clockMinRttUs=" << m_peerState.clockMinRttUs
        << " clockEpsilonUs=" << m_peerState.clockEpsilonUs
        << " peerClaims=" << (m_peerTopology.has_value() ? m_peerTopology->smartPortClaims.size() : 0) << "\n";
    oss << "ConfiguredMonitors:\n";

    for (auto const& e : m_monitors)
    {
        if (e->isSyntheticExternal) continue;
        auto const* inactive = FindMatchedInactiveDisplay(*e);
        std::string const devId = BleProtocol::NormalizeDeviceId(e->profile.bleDeviceId).value_or("-");
        std::string const nameUtf8 = Util::WideToUtf8(EntryName(*e));
        oss << "  - id=" << e->profile.id
            << " name=" << (nameUtf8.empty() ? "-" : nameUtf8)
            << " deviceId=" << devId
            << " linkedKey=" << ShortDisplayKeyUid(e->profile.linkedDisplayKey)
            << " phys=" << (e->hasPhysicalDisplay ? 1 : 0)
            << " inactive=" << (inactive ? (std::string("1(db=") + (inactive->activeInDatabase ? "1" : "0") + ")") : std::string("0"))
            << " softDisc=" << (e->isAutoSoftDisconnected ? 1 : 0)
            << " lockedPort=" << FormatOptInt(e->lockedLocalPort)
            << " lastKnownPort=" << FormatOptInt(e->profile.lastKnownLocalPort)
            << " pinnedPort=" << FormatOptInt(e->pinnedLocalPort)
            << " src=" << FormatOptInt(e->currentSource)
            << " portHosts=" << FormatPortHostsCompact(e->portHosts)
            << " peerClaims=" << FormatPortSetCompact(e->peerClaimedPorts)
            << " ble=" << BleStatusTag(e->bleStatus) << "(" << (e->bleHealth.online ? 1 : 0) << ")"
            << " adb=" << (e->adbHealth.online ? 1 : 0)
            << "\n";
    }
    std::string const nextSummary = oss.str();
    if (nextSummary == m_lastDiagSummaryText)
    {
        return;
    }
    if (MiDisplay::AppLogger::Shared().WriteRuntimeDiagnosticSummary(nextSummary))
    {
        m_lastDiagSummaryText = nextSummary;
    }
}

void AppState::ReconcileAllPortHosts(bool queryWhenIdle)
{
    for (auto const& entry : m_monitors)
    {
        if (entry->isSyntheticExternal) continue;
        bool const hasInactiveOrPeerClaim =
            (FindMatchedInactiveDisplay(*entry) != nullptr)
            || !FindPeerSmartPortClaimsForEntry(*entry).empty()
            || !entry->peerClaimedPorts.empty();
        if (entry->selection.IsOnline()
            || entry->publishedPortHostLease
            || entry->lockedLocalPort.has_value()
            || hasInactiveOrPeerClaim)
        {
            ReconcilePortHostForEntry(entry, queryWhenIdle);
        }
    }
}

void AppState::SchedulePostSwitchPortHostReconcile(std::shared_ptr<MonitorEntry> const& entry)
{
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    uint64_t generation = entry->connectionGeneration;
    try
    {
        std::thread([weakSelf, entry, generation, dispatch] {
            std::this_thread::sleep_for(std::chrono::milliseconds(1200));
            dispatch([weakSelf, entry, generation] {
                auto self = weakSelf.lock();
                if (!self || entry->connectionGeneration != generation) return;
                self->ReconcilePortHostForEntry(entry, true);
                if (entry->bleHealth.online && self->m_bleManager)
                {
                    self->RequestBleState(entry);
                }
            });
        }).detach();
    }
    catch (...)
    {
    }
}

void AppState::ReconcilePortHostForEntry(std::shared_ptr<MonitorEntry> const& entry, bool queryWhenIdle)
{
    if (m_handoff) return;
    if (!entry || entry->isSyntheticExternal || m_hostId.empty()) return;

    // 立即按值拷贝孤儿非活动屏字段，严禁跨后续 ReconcileOffHostDisconnect()/RefreshInactiveAvailableDisplays() 持有裸指针
    bool matchedInactivePresentInit = false;
    bool matchedInactiveDbInit = false;
    SystemDisplay::DisplayTransportFamily matchedInactiveFamilyInit = SystemDisplay::DisplayTransportFamily::Unknown;
    if (!entry->hasPhysicalDisplay && !entry->isAutoSoftDisconnected)
    {
        if (auto const* inactive = FindMatchedInactiveDisplay(*entry))
        {
            matchedInactivePresentInit = true;
            matchedInactiveDbInit = inactive->activeInDatabase;
            matchedInactiveFamilyInit = inactive->transportFamily;
        }
    }
    bool const matchedInactivePresent = matchedInactivePresentInit;
    bool const matchedInactiveDb = matchedInactiveDbInit;
    SystemDisplay::DisplayTransportFamily const matchedInactiveFamily = matchedInactiveFamilyInit;

    PortHostSync::PortHostAttributionEngine::Input input;
    input.localOs = BleProtocol::ConnectedHostOS::Win;
    input.localHostId = m_hostId;

    char const* lockSourceTag = "none";
    if (entry->hasPhysicalDisplay)
    {
        input.localPhysicalLink = entry->physicalTransportFamily;
        lockSourceTag = "active";
    }
    else if (entry->isAutoSoftDisconnected)
    {
        input.localPhysicalLink = entry->pinnedTransportFamily;
        lockSourceTag = "soft_disconnected";
    }

    input.currentSource = entry->currentSource;
    input.pluggedPorts = entry->pluggedPorts;
    if (entry->isAutoSoftDisconnected && entry->pinnedLocalPort.has_value() && input.pluggedPorts.has_value())
    {
        auto& vec = *input.pluggedPorts;
        if (std::find(vec.begin(), vec.end(), *entry->pinnedLocalPort) == vec.end())
        {
            vec.push_back(*entry->pinnedLocalPort);
        }
    }
    // 严格喂入显示器原始（未叠加 PeerLink 声明的）端口映射，避免合成对端徽标回灌残留
    input.reportedPortHosts = entry->rawPortHosts;
    input.previouslyPublishedLease = entry->publishedPortHostLease;
    // 仅把显示器真正存在的端口交给归属引擎（默认 29/23/24，含 USB-C 掩码位才加 30）
    input.supportedPorts = SupportedPortsFromMask(entry->supportedInputsMask);

    // 构造临时评估租约集合（绝不污染 entry->blePortLeases，绝不写入显示器 Settings.Global）
    std::vector<PortHostSync::PortHostLease> evalLeases;
    bool const hasRealBleLeases = entry->bleHealth.online && !entry->blePortHostUnsupported && !entry->blePortLeases.empty();
    if (hasRealBleLeases)
    {
        evalLeases = entry->blePortLeases;
    }

    auto const peerClaims = FindPeerSmartPortClaimsForEntry(*entry);
    entry->peerClaimedPorts.clear();
    if (!peerClaims.empty())
    {
        if (!hasRealBleLeases)
        {
            // 若无含 hostId 的 BLE 租约明细，保留已有 rawPortHosts 中的非本机 OS 端口以免被 non-empty existingLeases 吞掉
            for (auto const& [port, os] : entry->rawPortHosts)
            {
                if (!BleProtocol::IsValidSourceId(port) || os == BleProtocol::ConnectedHostOS::None) continue;
                if (os == BleProtocol::ConnectedHostOS::Win) continue;
                evalLeases.push_back(PortHostSync::PortHostLease{ port, os, "REMOTE_LEGACY", 0 });
            }
        }
        std::string const peerToken = PeerSyntheticPortHostToken();
        auto const normLocalHost = BleProtocol::NormalizeHostId(m_hostId);
        for (auto const& claim : peerClaims)
        {
            if (!BleProtocol::IsValidSourceId(claim.port)) continue;
            entry->peerClaimedPorts.insert(claim.port);
            auto osOpt = BleProtocol::ParseHostOs(PeerProtocol::NormalizePortClaimHostOs(claim.hostOs));
            if (!osOpt || *osOpt == BleProtocol::ConnectedHostOS::None) continue;

            bool hasOtherHostLeaseOnPort = false;
            for (auto const& lease : evalLeases)
            {
                if (lease.source != claim.port) continue;
                auto const normLeaseHost = BleProtocol::NormalizeHostId(lease.hostId);
                bool const isOwn = (!lease.hostId.empty() && lease.hostId == m_hostId)
                    || (normLocalHost && normLeaseHost && *normLeaseHost == *normLocalHost);
                if (!isOwn)
                {
                    hasOtherHostLeaseOnPort = true;
                    break;
                }
            }
            if (!hasOtherHostLeaseOnPort)
            {
                evalLeases.push_back(PortHostSync::PortHostLease{ claim.port, *osOpt, peerToken, 0 });
            }
            if (input.pluggedPorts.has_value())
            {
                auto& vec = *input.pluggedPorts;
                if (std::find(vec.begin(), vec.end(), claim.port) == vec.end())
                {
                    vec.push_back(claim.port);
                }
            }
        }
    }
    input.existingLeases = std::move(evalLeases);

    std::optional<int> trustedInactivePort;
    if (matchedInactivePresent && matchedInactiveDb)
    {
        auto const otherHostOccupied = CollectOtherHostOccupiedPorts(
            input.existingLeases,
            peerClaims,
            entry->rawPortHosts);
        SystemDisplay::InactiveAvailableDisplay inactiveSnapshot{};
        inactiveSnapshot.activeInDatabase = matchedInactiveDb;
        inactiveSnapshot.transportFamily = matchedInactiveFamily;
        trustedInactivePort = ResolveTrustedInactiveLocalPort(
            *entry,
            inactiveSnapshot,
            input.supportedPorts,
            otherHostOccupied);
        if (trustedInactivePort.has_value())
        {
            input.localPhysicalLink = matchedInactiveFamily;
            lockSourceTag = "inactive_db";
            if (input.pluggedPorts.has_value())
            {
                auto& vec = *input.pluggedPorts;
                if (std::find(vec.begin(), vec.end(), *trustedInactivePort) == vec.end())
                {
                    vec.push_back(*trustedInactivePort);
                }
            }
        }
    }

    if (entry->isAutoSoftDisconnected && entry->pinnedLocalPort.has_value())
    {
        input.previousLockedLocalPort = entry->pinnedLocalPort;
    }
    else if (trustedInactivePort.has_value())
    {
        input.previousLockedLocalPort = *trustedInactivePort;
    }
    else if (entry->lockedLocalPort.has_value())
    {
        input.previousLockedLocalPort = entry->lockedLocalPort;
    }

    auto decision = PortHostSync::PortHostAttributionEngine::Evaluate(input);
    auto const prevLockedPort = entry->lockedLocalPort;
    auto nextLockedPort = decision.lockedLocalPort;
    if (entry->isAutoSoftDisconnected && !nextLockedPort.has_value() && entry->pinnedLocalPort.has_value())
    {
        nextLockedPort = entry->pinnedLocalPort;
    }
    bool const portLockChanged = (prevLockedPort != nextLockedPort);
    entry->lockedLocalPort = nextLockedPort;

    auto nextPortHosts = ApplyPeerClaimsOverlayToPortHosts(*entry, decision.displayPortHosts);
    if (nextPortHosts != entry->portHosts)
    {
        entry->portHosts = std::move(nextPortHosts);
        Notify();
    }
    if (portLockChanged)
    {
        MiDisplay::AppLogger::Shared().Info(
            "PortHost lock changed monitor=" + entry->profile.id
                + " port=" + FormatOptInt(prevLockedPort) + "->" + FormatOptInt(entry->lockedLocalPort)
                + " source=" + lockSourceTag,
            MiDisplay::LogCategory::Input);
        PersistLastKnownLocalPortIfChanged(*entry);
        if (m_initialized)
        {
            ReconcileOffHostDisconnect();
            auto const currentTopo = BuildLocalPeerTopology();
            auto const currentSig = BuildPeerTopologyVisibilitySignature(currentTopo);
            if (currentSig != m_lastPublishedPeerTopologySig)
            {
                SendPeerTopologyIfConnected();
            }
        }
        UpdateRuntimeDiagnosticSummary();
    }
    else if (entry->hasPhysicalDisplay
        && entry->lockedLocalPort.has_value()
        && entry->profile.lastKnownLocalPort != entry->lockedLocalPort)
    {
        PersistLastKnownLocalPortIfChanged(*entry);
    }

    using ActionKind = PortHostSync::PortHostAttributionEngine::ActionKind;

    // 软断开或孤儿非活动物理屏期间显卡停发信号时，显示器 TvInputManager 会上报本机端口未插线（hw.unplugged）：
    // 本地继续粘性保留 lockedLocalPort 与 displayPortHosts，但跳过向显示器发送远端 PORT_HOST claim 写请求，防乒乓。
    bool const suppressSoftDisconnectedClaim =
        entry->isAutoSoftDisconnected
        && entry->pinnedLocalPort.has_value()
        && entry->rawHardwarePluggedPorts.has_value()
        && PortHostSync::IsHardwareUnplugged(*entry->pinnedLocalPort, entry->rawHardwarePluggedPorts);
    bool const suppressInactiveUnpluggedClaim =
        (matchedInactivePresent && matchedInactiveDb)
        && BleProtocol::IsValidSourceId(decision.actionSource)
        && entry->rawHardwarePluggedPorts.has_value()
        && PortHostSync::IsHardwareUnplugged(decision.actionSource, entry->rawHardwarePluggedPorts);
    bool const suppressRemoteClaim = suppressSoftDisconnectedClaim || suppressInactiveUnpluggedClaim;

    if (entry->bleHealth.online && m_bleManager && !entry->blePortHostUnsupported)
    {
        uint64_t generation = entry->connectionGeneration;
        auto weakSelf = weak_from_this();
        auto dispatch = m_dispatch;

        if (decision.action == ActionKind::Claim)
        {
            if (suppressRemoteClaim)
            {
                if (queryWhenIdle || entry->selection.primary == BleProtocol::TransportKind::Bluetooth)
                {
                    RequestBleStateIfDue(entry);
                }
                return;
            }

            // 9 秒同端口 Claim 节流（与 macOS 对齐）：已发布租约、同端口、无需清理旧端口且距上次成功 claim < 9s 时跳过，
            // 彻底阻断 STATE -> claim -> STATE 乒乓风暴；跳过期间仍按节拍拉取 STATE 保持 HDR / 音量 / 亮度等同步
            auto claimNow = std::chrono::steady_clock::now();
            bool throttled = !decision.clearPreviousPort.has_value() &&
                             entry->publishedPortHostLease &&
                             entry->lastClaimedPort == decision.actionSource &&
                             entry->lastPortHostClaimAt != std::chrono::steady_clock::time_point{} &&
                             (claimNow - entry->lastPortHostClaimAt) < kPortHostClaimThrottle;
            if (throttled)
            {
                if (entry->selection.primary == BleProtocol::TransportKind::Bluetooth && entry->bleHealth.online)
                {
                    RequestBleStateIfDue(entry);
                }
                return;
            }

            if (decision.clearPreviousPort.has_value())
            {
                m_bleManager->Send(
                    entry->profile.id,
                    BleProtocol::Command::PortHostClear(*decision.clearPreviousPort, m_hostId),
                    {});
            }
            int claimedPort = decision.actionSource;
            m_bleManager->Send(
                entry->profile.id,
                BleProtocol::Command::PortHostClaim(decision.actionSource, "win", m_hostId),
                [weakSelf, entry, generation, dispatch, claimedPort](
                    std::optional<BleProtocol::Response> const& resp,
                    std::optional<int>) {
                    dispatch([weakSelf, entry, generation, resp, claimedPort] {
                        auto self = weakSelf.lock();
                        if (!self || entry->connectionGeneration != generation) return;
                        if (resp && resp->ok)
                        {
                            entry->publishedPortHostLease = true;
                            entry->lastClaimedPort = claimedPort;
                            entry->lastPortHostClaimAt = std::chrono::steady_clock::now();
                            if (resp->portLeaseDetails.has_value())
                            {
                                entry->blePortLeases = PortHostSync::LeasesFromBleResponse(*resp);
                            }
                            bool changed = false;
                            if (resp->pluggedPorts.has_value())
                            {
                                entry->rawHardwarePluggedPorts = *resp->pluggedPorts;
                                entry->pluggedPorts = *resp->pluggedPorts;
                                if (entry->isAutoSoftDisconnected && entry->pinnedLocalPort.has_value())
                                {
                                    auto& vec = *entry->pluggedPorts;
                                    if (std::find(vec.begin(), vec.end(), *entry->pinnedLocalPort) == vec.end())
                                    {
                                        vec.push_back(*entry->pinnedLocalPort);
                                    }
                                }
                            }
                            if (resp->portHosts.has_value())
                            {
                                self->RefreshEntryPeerClaimedPorts(*entry);
                                entry->rawPortHosts = PortHostSync::FilterPortHostsByPlugged(*resp->portHosts, entry->pluggedPorts);
                                auto filtered = self->ApplyPeerClaimsOverlayToPortHosts(*entry, entry->rawPortHosts);
                                if (filtered != entry->portHosts)
                                {
                                    entry->portHosts = std::move(filtered);
                                    changed = true;
                                }
                            }
                            if (changed) self->Notify();
                            return;
                        }
                        if (resp && BleProtocol::IsUnknownCommandError(resp->err))
                        {
                            entry->blePortHostUnsupported = true;
                            if (entry->profile.HasValidAdb())
                            {
                                self->SyncPortHostViaAdb(entry);
                                self->TryBackgroundUpgradeMonitorApk(entry);
                            }
                        }
                        else if (!resp && entry->adbHealth.online)
                        {
                            self->SyncPortHostViaAdb(entry);
                        }
                    });
                });
        }
        else if (decision.action == ActionKind::Clear)
        {
            m_bleManager->Send(
                entry->profile.id,
                BleProtocol::Command::PortHostClear(decision.actionSource, m_hostId),
                [weakSelf, entry, generation, dispatch](
                    std::optional<BleProtocol::Response> const& resp,
                    std::optional<int>) {
                    dispatch([weakSelf, entry, generation, resp] {
                        auto self = weakSelf.lock();
                        if (!self || entry->connectionGeneration != generation) return;
                        if (resp && resp->ok)
                        {
                            entry->publishedPortHostLease = false;
                            entry->lastClaimedPort.reset();
                            entry->lastPortHostClaimAt = {};
                            if (resp->portLeaseDetails.has_value())
                            {
                                entry->blePortLeases = PortHostSync::LeasesFromBleResponse(*resp);
                            }
                            bool changed = false;
                            if (resp->pluggedPorts.has_value())
                            {
                                entry->rawHardwarePluggedPorts = *resp->pluggedPorts;
                                entry->pluggedPorts = *resp->pluggedPorts;
                            }
                            if (resp->portHosts.has_value())
                            {
                                self->RefreshEntryPeerClaimedPorts(*entry);
                                entry->rawPortHosts = PortHostSync::FilterPortHostsByPlugged(*resp->portHosts, entry->pluggedPorts);
                                auto filtered = self->ApplyPeerClaimsOverlayToPortHosts(*entry, entry->rawPortHosts);
                                if (filtered != entry->portHosts)
                                {
                                    entry->portHosts = std::move(filtered);
                                    changed = true;
                                }
                            }
                            if (changed) self->Notify();
                            return;
                        }
                        if (resp && BleProtocol::IsUnknownCommandError(resp->err))
                        {
                            entry->blePortHostUnsupported = true;
                            if (entry->profile.HasValidAdb())
                            {
                                self->SyncPortHostViaAdb(entry);
                                self->TryBackgroundUpgradeMonitorApk(entry);
                            }
                        }
                        else if (!resp && entry->adbHealth.online)
                        {
                            self->SyncPortHostViaAdb(entry);
                        }
                    });
                });
        }
        else if (queryWhenIdle)
        {
            RequestBleState(entry);
        }
        return;
    }

    if (entry->profile.HasValidAdb() && (entry->adbHealth.online || entry->blePortHostUnsupported))
    {
        bool const hasRemoteAction =
            decision.action == ActionKind::Clear
            || (decision.action == ActionKind::Claim && !suppressRemoteClaim);
        if (hasRemoteAction || queryWhenIdle)
        {
            SyncPortHostViaAdb(entry);
        }
    }
}

void AppState::SyncPortHostViaAdb(std::shared_ptr<MonitorEntry> const& entry)
{
    auto addressOpt = entry->profile.NormalizedAdbAddress();
    if (!addressOpt || !entry->profile.HasValidAdb()) return;
    if (entry->portHostAdbSyncing.exchange(true)) return;

    std::wstring address = *addressOpt;
    uint64_t generation = entry->connectionGeneration;
    std::string hostId = m_hostId;
    bool const isSoftDisconnected = entry->isAutoSoftDisconnected;
    std::optional<int> const pinnedPort = entry->pinnedLocalPort;
    bool matchedInactiveDbInit = false;
    SystemDisplay::DisplayTransportFamily matchedInactiveFamilyInit = SystemDisplay::DisplayTransportFamily::Unknown;
    if (!entry->hasPhysicalDisplay && !isSoftDisconnected)
    {
        if (auto const* inactive = FindMatchedInactiveDisplay(*entry))
        {
            matchedInactiveDbInit = inactive->activeInDatabase;
            matchedInactiveFamilyInit = inactive->transportFamily;
        }
    }
    bool const isInactiveDb = matchedInactiveDbInit;
    SystemDisplay::DisplayTransportFamily const matchedInactiveFamily = matchedInactiveFamilyInit;
    std::optional<int> currentSource = entry->currentSource;
    bool prevPublished = entry->publishedPortHostLease;
    std::vector<int> supportedPorts = SupportedPortsFromMask(entry->supportedInputsMask);
    auto const peerClaims = FindPeerSmartPortClaimsForEntry(*entry);
    std::string const peerToken = PeerSyntheticPortHostToken();
    std::optional<int> inactiveExemptPort;
    if (isInactiveDb)
    {
        auto const otherHostOccupied = CollectOtherHostOccupiedPorts(
            entry->blePortLeases,
            peerClaims,
            entry->rawPortHosts);
        SystemDisplay::InactiveAvailableDisplay inactiveSnapshot{};
        inactiveSnapshot.activeInDatabase = true;
        inactiveSnapshot.transportFamily = matchedInactiveFamily;
        inactiveExemptPort = ResolveTrustedInactiveLocalPort(
            *entry,
            inactiveSnapshot,
            supportedPorts,
            otherHostOccupied);
    }
    bool const useInactiveTrustedLink = isInactiveDb && inactiveExemptPort.has_value();
    char const* lockSourceTag = entry->hasPhysicalDisplay
        ? "active"
        : (isSoftDisconnected ? "soft_disconnected" : (useInactiveTrustedLink ? "inactive_db" : "none"));
    std::optional<SystemDisplay::DisplayTransportFamily> localLink = entry->hasPhysicalDisplay
        ? std::optional<SystemDisplay::DisplayTransportFamily>(entry->physicalTransportFamily)
        : (isSoftDisconnected
            ? std::optional<SystemDisplay::DisplayTransportFamily>(entry->pinnedTransportFamily)
            : (useInactiveTrustedLink
                ? std::optional<SystemDisplay::DisplayTransportFamily>(matchedInactiveFamily)
                : std::nullopt));
    std::optional<int> prevLocked;
    if (isSoftDisconnected && pinnedPort.has_value())
    {
        prevLocked = pinnedPort;
    }
    else if (useInactiveTrustedLink)
    {
        prevLocked = *inactiveExemptPort;
    }
    else if (entry->lockedLocalPort.has_value())
    {
        prevLocked = entry->lockedLocalPort;
    }
    auto self = shared_from_this();

    try
    {
        std::thread([self, entry, address, generation, hostId, localLink, currentSource, prevLocked, prevPublished,
                     supportedPorts, isSoftDisconnected, pinnedPort, isInactiveDb, inactiveExemptPort,
                     peerClaims, peerToken, lockSourceTag] {
            std::optional<int> nextLocked = prevLocked;
            bool nextPublished = prevPublished;
            std::optional<std::vector<int>> nextRawPlugged;
            std::optional<std::vector<int>> nextPlugged;
            std::optional<std::unordered_map<int, BleProtocol::ConnectedHostOS>> nextPortHosts;

            try
            {
                auto combinedWide = Adb::Shell(
                    address,
                    L"cat /proc/uptime; echo ___MIDISPLAY_SEP___; settings get global midisplay_port_hosts; echo ___MIDISPLAY_SEP___; dumpsys tv_input",
                    4000);
                if (combinedWide)
                {
                    std::string combined = Util::WideToUtf8(*combinedWide);
                    static constexpr std::string_view kSep = "___MIDISPLAY_SEP___";
                    auto p1 = combined.find(kSep);
                    auto p2 = (p1 == std::string::npos) ? std::string::npos : combined.find(kSep, p1 + kSep.size());
                    if (p1 != std::string::npos && p2 != std::string::npos)
                    {
                        std::string_view uptimeRaw(combined.data(), p1);
                        std::string_view settingsRaw(combined.data() + p1 + kSep.size(), p2 - (p1 + kSep.size()));
                        std::string_view dumpsysRaw(combined.data() + p2 + kSep.size(), combined.size() - (p2 + kSep.size()));

                        if (auto nowUptime = PortHostSync::ParseUptimeSeconds(uptimeRaw))
                        {
                            auto existingLeases = PortHostSync::ParseSettingsGlobal(settingsRaw, *nowUptime);
                            auto rawPlugged = PortHostSync::ParseDumpsysTvInput(dumpsysRaw);
                            nextRawPlugged = rawPlugged;
                            auto plugged = rawPlugged;
                            auto effectiveLocalLink = localLink;
                            auto effectivePrevLocked = prevLocked;
                            auto effectiveInactiveExemptPort = inactiveExemptPort;
                            auto const normLocalHost = BleProtocol::NormalizeHostId(hostId);
                            if (isInactiveDb && effectiveInactiveExemptPort.has_value())
                            {
                                for (auto const& lease : existingLeases)
                                {
                                    if (lease.source != *effectiveInactiveExemptPort) continue;
                                    auto const normLeaseHost = BleProtocol::NormalizeHostId(lease.hostId);
                                    bool const isOwn = (!lease.hostId.empty() && lease.hostId == hostId)
                                        || (normLocalHost && normLeaseHost && *normLeaseHost == *normLocalHost);
                                    if (!isOwn)
                                    {
                                        effectiveInactiveExemptPort.reset();
                                        effectiveLocalLink.reset();
                                        effectivePrevLocked.reset();
                                        break;
                                    }
                                }
                            }
                            if (isSoftDisconnected && pinnedPort.has_value() && plugged.has_value())
                            {
                                if (std::find(plugged->begin(), plugged->end(), *pinnedPort) == plugged->end())
                                {
                                    plugged->push_back(*pinnedPort);
                                }
                            }
                            if (effectiveInactiveExemptPort.has_value() && plugged.has_value())
                            {
                                if (std::find(plugged->begin(), plugged->end(), *effectiveInactiveExemptPort) == plugged->end())
                                {
                                    plugged->push_back(*effectiveInactiveExemptPort);
                                }
                            }
                            nextPlugged = plugged;

                            // 仅在内存评估时叠加 PeerLink 合成租约，严禁把合成租约写入显示器 Settings.Global
                            auto evalLeases = existingLeases;
                            auto evalPlugged = plugged;
                            for (auto const& claim : peerClaims)
                            {
                                if (!BleProtocol::IsValidSourceId(claim.port)) continue;
                                auto osOpt = BleProtocol::ParseHostOs(PeerProtocol::NormalizePortClaimHostOs(claim.hostOs));
                                if (!osOpt || *osOpt == BleProtocol::ConnectedHostOS::None) continue;
                                bool hasOtherLease = false;
                                for (auto const& lease : evalLeases)
                                {
                                    if (lease.source != claim.port) continue;
                                    auto const normLeaseHost = BleProtocol::NormalizeHostId(lease.hostId);
                                    bool const isOwn = (!lease.hostId.empty() && lease.hostId == hostId)
                                        || (normLocalHost && normLeaseHost && *normLeaseHost == *normLocalHost);
                                    if (!isOwn)
                                    {
                                        hasOtherLease = true;
                                        break;
                                    }
                                }
                                if (!hasOtherLease)
                                {
                                    evalLeases.push_back(PortHostSync::PortHostLease{ claim.port, *osOpt, peerToken, 0 });
                                }
                                if (evalPlugged.has_value()
                                    && std::find(evalPlugged->begin(), evalPlugged->end(), claim.port) == evalPlugged->end())
                                {
                                    evalPlugged->push_back(claim.port);
                                }
                            }

                            PortHostSync::PortHostAttributionEngine::Input input;
                            input.localOs = BleProtocol::ConnectedHostOS::Win;
                            input.localHostId = hostId;
                            input.localPhysicalLink = effectiveLocalLink;
                            input.currentSource = currentSource;
                            input.pluggedPorts = evalPlugged;
                            input.existingLeases = std::move(evalLeases);
                            input.previousLockedLocalPort = effectivePrevLocked;
                            input.previouslyPublishedLease = prevPublished;
                            input.supportedPorts = supportedPorts;

                            auto decision = PortHostSync::PortHostAttributionEngine::Evaluate(input);
                            nextLocked = decision.lockedLocalPort;

                            bool const skipSoftDisconnectedRemoteClaim =
                                isSoftDisconnected
                                && pinnedPort.has_value()
                                && rawPlugged.has_value()
                                && PortHostSync::IsHardwareUnplugged(*pinnedPort, rawPlugged);
                            bool const skipInactiveRemoteClaim =
                                isInactiveDb
                                && BleProtocol::IsValidSourceId(decision.actionSource)
                                && rawPlugged.has_value()
                                && PortHostSync::IsHardwareUnplugged(decision.actionSource, rawPlugged);
                            bool const skipRemoteClaim = skipSoftDisconnectedRemoteClaim || skipInactiveRemoteClaim;

                            std::vector<PortHostSync::PortHostLease> finalLeases = existingLeases;
                            using ActionKind = PortHostSync::PortHostAttributionEngine::ActionKind;
                            if (decision.action == ActionKind::Claim && !skipRemoteClaim)
                            {
                                finalLeases = PortHostSync::ApplyClaimToLeases(
                                    existingLeases,
                                    decision.actionSource,
                                    BleProtocol::ConnectedHostOS::Win,
                                    hostId,
                                    *nowUptime);
                                std::string encoded = PortHostSync::SerializeSettingsGlobal(finalLeases);
                                if (Adb::Shell(address, L"settings put global midisplay_port_hosts " + Util::Utf8ToWide(encoded), 3000))
                                {
                                    nextPublished = true;
                                }
                            }
                            else if (decision.action == ActionKind::Clear)
                            {
                                finalLeases = PortHostSync::ApplyClearToLeases(
                                    existingLeases,
                                    decision.actionSource,
                                    hostId,
                                    *nowUptime);
                                std::string encoded = PortHostSync::SerializeSettingsGlobal(finalLeases);
                                if (Adb::Shell(address, L"settings put global midisplay_port_hosts " + Util::Utf8ToWide(encoded), 3000))
                                {
                                    nextPublished = false;
                                }
                            }

                            nextPortHosts = PortHostSync::ToPortOsMap(finalLeases, plugged);
                            if (skipRemoteClaim && decision.lockedLocalPort.has_value())
                            {
                                (*nextPortHosts)[*decision.lockedLocalPort] = BleProtocol::ConnectedHostOS::Win;
                            }
                            else if (skipSoftDisconnectedRemoteClaim && pinnedPort.has_value())
                            {
                                (*nextPortHosts)[*pinnedPort] = BleProtocol::ConnectedHostOS::Win;
                            }
                        }
                    }
                }
            }
            catch (...)
            {
            }

            self->Post([self, entry, generation, nextLocked, nextPublished, nextRawPlugged, nextPlugged, nextPortHosts, lockSourceTag] {
                entry->portHostAdbSyncing = false;
                if (entry->connectionGeneration != generation) return;

                auto const prevLockedOnMain = entry->lockedLocalPort;
                auto resolvedLocked = nextLocked;
                if (entry->isAutoSoftDisconnected && !resolvedLocked.has_value() && entry->pinnedLocalPort.has_value())
                {
                    resolvedLocked = entry->pinnedLocalPort;
                }
                bool const portLockChanged = (prevLockedOnMain != resolvedLocked);
                entry->lockedLocalPort = resolvedLocked;
                entry->publishedPortHostLease = nextPublished;
                bool changed = false;
                if (nextRawPlugged.has_value())
                {
                    entry->rawHardwarePluggedPorts = *nextRawPlugged;
                }
                if (nextPlugged.has_value())
                {
                    entry->pluggedPorts = *nextPlugged;
                }
                self->RefreshEntryPeerClaimedPorts(*entry);
                if (nextPortHosts.has_value())
                {
                    entry->rawPortHosts = *nextPortHosts;
                    auto overlaid = self->ApplyPeerClaimsOverlayToPortHosts(*entry, entry->rawPortHosts);
                    if (overlaid != entry->portHosts)
                    {
                        entry->portHosts = std::move(overlaid);
                        changed = true;
                    }
                }
                if (portLockChanged)
                {
                    MiDisplay::AppLogger::Shared().Info(
                        "PortHost lock changed monitor=" + entry->profile.id
                            + " port=" + FormatOptInt(prevLockedOnMain) + "->" + FormatOptInt(entry->lockedLocalPort)
                            + " source=" + lockSourceTag,
                        MiDisplay::LogCategory::Input);
                    self->PersistLastKnownLocalPortIfChanged(*entry);
                    if (self->m_initialized)
                    {
                        self->ReconcileOffHostDisconnect();
                        auto const currentTopo = self->BuildLocalPeerTopology();
                        auto const currentSig = BuildPeerTopologyVisibilitySignature(currentTopo);
                        if (currentSig != self->m_lastPublishedPeerTopologySig)
                        {
                            self->SendPeerTopologyIfConnected();
                        }
                    }
                    self->UpdateRuntimeDiagnosticSummary();
                }
                else if (entry->hasPhysicalDisplay
                    && entry->lockedLocalPort.has_value()
                    && entry->profile.lastKnownLocalPort != entry->lockedLocalPort)
                {
                    self->PersistLastKnownLocalPortIfChanged(*entry);
                }
                if (changed)
                {
                    self->Notify();
                }
            });
        }).detach();
    }
    catch (...)
    {
        entry->portHostAdbSyncing = false;
    }
}

void AppState::TryBackgroundUpgradeMonitorApk(std::shared_ptr<MonitorEntry> const& entry)
{
    if (!entry || entry->apkUpgradeAttempted || !entry->profile.HasValidAdb()) return;
    auto addressOpt = entry->profile.NormalizedAdbAddress();
    auto apkPath = BleProvisioner::BundledApkPath();
    if (!addressOpt || !apkPath) return;

    entry->apkUpgradeAttempted = true;
    std::wstring address = *addressOpt;
    std::wstring apk = *apkPath;
    uint64_t generation = entry->connectionGeneration;
    auto self = shared_from_this();

    try
    {
        std::thread([self, entry, address, apk, generation] {
            bool upgraded = false;
            try
            {
                if (auto res = Adb::Exec(address, { L"install", L"-r", apk }, 30000))
                {
                    if (res->exitCode == 0 && res->output.find(L"Success") != std::wstring::npos)
                    {
                        upgraded = true;
                    }
                }
            }
            catch (...)
            {
            }

            if (upgraded)
            {
                // #21 覆盖安装会终止旧进程：通过已导出的 BootReceiver 广播唤醒 BleControlService 前台服务
                try
                {
                    Adb::Shell(
                        address,
                        L"am broadcast --include-stopped-packages "
                        L"-n com.monitorswitch.ble/.BootReceiver "
                        L"-a com.monitorswitch.ble.ACTION_KEEP_ALIVE",
                        5000);
                }
                catch (...)
                {
                }
                self->Post([self, entry, generation] {
                    if (entry->connectionGeneration != generation) return;
                    entry->blePortHostUnsupported = false;
                    // 升级后启用了 BLE 的显示器：立即打破退避快速重连新进程
                    if (entry->profile.HasValidBle() && self->m_bleManager)
                    {
                        self->m_bleManager->Reconnect(entry->profile.id);
                    }
                    MiDisplay::AppLogger::Shared().Info(
                        "Monitor BLE APK upgraded in background for PORT_HOST support",
                        MiDisplay::LogCategory::Ble);
                });
            }
        }).detach();
    }
    catch (...)
    {
    }
}

void AppState::RestoreGamma(MonitorEntry const& entry)
{
    if (!entry.gdiDeviceName.empty())
    {
        SystemDisplay::GammaBlanker::Instance().Restore(entry.gdiDeviceName);
        AlphaDimmingOverlay::OverlayManager::Instance().Restore(entry.gdiDeviceName);
    }
}

void AppState::SyncScreenOffFlag(MonitorEntry& entry)
{
    bool machineOff = entry.screenOff.IsScreenOff();
    if (entry.isScreenOff && !machineOff)
    {
        RestoreGamma(entry);
    }
    entry.isScreenOff = machineOff;
}

void AppState::ReconcileScreenOff(MonitorEntry& entry, int reportedBacklight)
{
    // 仅在上报值与当前软熄屏标记矛盾时才干预，避免周期性状态上报打断正在进行的 3 秒倒计时
    if (reportedBacklight > 0 && entry.isScreenOff)
    {
        entry.screenOff.HandleExternalBacklightChanged(reportedBacklight);
        SyncScreenOffFlag(entry);
    }
    else if (reportedBacklight <= 0 && !entry.isScreenOff)
    {
        entry.screenOff.HandleExternalBacklightChanged(0);
        SyncScreenOffFlag(entry);
    }
}

void AppState::ClearScreenOffForExternalWake(MonitorEntry& entry)
{
    // 切换画面模式 / 信号源必然点亮显示器：清除软熄屏标记并还原 Gamma
    entry.screenOff.HandleExternalInputSourceChanged();
    SyncScreenOffFlag(entry);
}

void AppState::ClearEntrySoftDisconnectPin(MonitorEntry& entry) noexcept
{
    entry.isAutoSoftDisconnected = false;
    entry.pinnedDisplayKey.clear();
    entry.pinnedSystemName.clear();
    entry.pinnedIsPortrait = false;
    entry.pinnedTransportFamily = SystemDisplay::DisplayTransportFamily::Unknown;
    entry.pinnedLocalPort.reset();
}

uint64_t AppState::MonotonicNowMs() const noexcept
{
    auto delta = std::chrono::steady_clock::now() - m_monotonicEpoch;
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(delta).count();
    return 1000ULL + static_cast<uint64_t>(ms > 0 ? ms : 0);
}

void AppState::ReloadOffHostAutoDisconnectSetting()
{
    // 异机分屏自动软断开拓扑始终默认静默开启，不因历史注册表值关闭
    bool const enabled = true;
    m_offHostAutoDisconnectEnabled = enabled;

    if (!enabled)
    {
        bool anyRestored = false;
        bool anyPending = false;
        for (auto const& entry : m_monitors)
        {
            if (!entry->isAutoSoftDisconnected) continue;
            if (!entry->pinnedDisplayKey.empty())
            {
                SystemDisplay::CcdOperationDiagnostics ccdDiag{};
                if (SystemDisplay::CcdSoftDisconnectManager::Instance().SoftReconnect(entry->pinnedDisplayKey, &ccdDiag))
                {
                    auto restoredPort = entry->pinnedLocalPort;
                    ClearEntrySoftDisconnectPin(*entry);
                    m_offHostCoordinator.NotifyReconnectSucceeded(entry->profile.id);
                    if (!entry->lockedLocalPort.has_value() && restoredPort.has_value())
                    {
                        entry->lockedLocalPort = restoredPort;
                    }
                    anyRestored = true;
                }
                else
                {
                    anyPending = true;
                    MiDisplay::AppLogger::Shared().Warn(
                        "Off-host auto-disconnect disabled; SoftReconnect deferred for monitor="
                            + entry->profile.id + " branch=" + (ccdDiag.branch.empty() ? "none" : ccdDiag.branch)
                            + " status=" + std::to_string(ccdDiag.lastStatus),
                        MiDisplay::LogCategory::Topology);
                }
            }
            else
            {
                auto restoredPort = entry->pinnedLocalPort;
                ClearEntrySoftDisconnectPin(*entry);
                m_offHostCoordinator.NotifyReconnectSucceeded(entry->profile.id);
                if (!entry->lockedLocalPort.has_value() && restoredPort.has_value())
                {
                    entry->lockedLocalPort = restoredPort;
                }
                anyRestored = true;
            }
        }
        if (anyRestored)
        {
            uint64_t const nowMs = MonotonicNowMs();
            m_lastSoftReconnectAtMs = nowMs;
            ArmSwitchOsLayoutSuppression(6000ULL);
            MiDisplay::AppLogger::Shared().Info(
                anyPending
                    ? "Off-host auto-disconnect disabled; partially restored displays, retrying remaining"
                    : "Off-host auto-disconnect disabled; restored all soft-disconnected displays",
                MiDisplay::LogCategory::Topology);
            RefreshPhysicalDisplays();
            // 软重连后立即把 旋转 / 分辨率 / 刷新率 收敛回规范托管
            if (EnforceModeAndRotationCustody("offhost_disabled_restore"))
            {
                RefreshPhysicalDisplays();
            }
        }
        if (anyPending)
        {
            // 保留失败条目的 isAutoSoftDisconnected = true，通过 Stage 1a 阶梯重试直至全部真实点亮
            ReconcileOffHostDisconnect();
        }
        else
        {
            if (OnScheduleOffHostTimer)
            {
                OnScheduleOffHostTimer(std::nullopt);
            }
            m_offHostCoordinator.Reset();
            UpdateRuntimeDiagnosticSummary();
        }
        Notify();
        return;
    }

    ReconcileOffHostDisconnect();
    Notify();
}

bool AppState::IsSmartMonitorConfirmedActiveOnPeer(MonitorEntry const& entry) const
{
    if (!m_peerState.controlConnected || !m_peerTopology.has_value())
    {
        return false;
    }
    auto normLocalSmartId = BleProtocol::NormalizeDeviceId(entry.profile.bleDeviceId);
    if (!normLocalSmartId.has_value() || normLocalSmartId->empty())
    {
        return false;
    }
    for (auto const& disp : m_peerTopology->displays)
    {
        if (!disp.isActive) continue;
        auto normPeerSmartId = BleProtocol::NormalizeDeviceId(disp.smartMonitorId);
        if (normPeerSmartId.has_value() && *normPeerSmartId == *normLocalSmartId)
        {
            return true;
        }
    }
    return false;
}

void AppState::TickOffHostDisconnect()
{
    ReconcileOffHostDisconnect();
}

void AppState::ReconcileOffHostDisconnect()
{
    if (m_handoff) return;
    if (m_shutdownPrepared) return;
    if (m_reconcilingOffHost)
    {
        m_reconcileOffHostPending = true;
        return;
    }
    if (!m_initialized)
    {
        if (!m_offHostAutoDisconnectEnabled)
        {
            SystemDisplay::CcdSoftDisconnectManager::Instance().RestoreAll();
        }
        return;
    }

    for (int pass = 0; pass < 2; ++pass)
    {
        m_reconcileOffHostPending = false;
        {
            struct ReentrancyGuard
            {
                bool& flag;
                explicit ReentrancyGuard(bool& f) noexcept : flag(f) { flag = true; }
                ~ReentrancyGuard() noexcept { flag = false; }
            } guard(m_reconcilingOffHost);

    RefreshInactiveAvailableDisplays();

    auto const steadyNow = std::chrono::steady_clock::now();
    for (auto const& entry : m_monitors)
    {
        if (entry->pendingLocalSwitchTarget.has_value()
            && entry->pendingLocalSwitchExpiresAt != std::chrono::steady_clock::time_point{}
            && steadyNow >= entry->pendingLocalSwitchExpiresAt)
        {
            entry->pendingLocalSwitchTarget.reset();
            entry->pendingLocalSwitchExpiresAt = {};
        }
    }

    uint64_t const nowMs = MonotonicNowMs();
    bool const inWakeGrace = (nowMs < m_wakeUnplugGraceUntilMs);

    struct EvalMeta
    {
        bool peerActive{ false };
        OffHostDisconnect::TargetAvailability avail{ OffHostDisconnect::TargetAvailability::Available };
        int32_t probeStatus{ 0 };
        bool dbActive{ false };
        bool wakeGrace{ false };
    };

    std::vector<OffHostDisconnect::MonitorEvaluationInput> inputs;
    std::unordered_map<std::string, EvalMeta> evalMetaById;
    inputs.reserve(m_monitors.size());
    for (auto const& entry : m_monitors)
    {
        if (entry->isSyntheticExternal) continue;
        // 尊重用户手动单屏软断开：避免自动异机对账覆盖手动关闭状态
        if ((!entry->physicalDisplayKey.empty() && m_manualSoftDisconnectedKeys.contains(entry->physicalDisplayKey))
            || (!entry->pinnedDisplayKey.empty() && m_manualSoftDisconnectedKeys.contains(entry->pinnedDisplayKey)))
        {
            continue;
        }
        OffHostDisconnect::MonitorEvaluationInput in;
        in.monitorId = entry->profile.id;
        in.isOnline = entry->selection.IsOnline();
        in.hasPhysicalDisplay = entry->hasPhysicalDisplay;
        in.physicalDisplayKey = entry->physicalDisplayKey;
        in.isAutoSoftDisconnected = entry->isAutoSoftDisconnected;
        in.pinnedDisplayKey = entry->pinnedDisplayKey;
        in.lockedLocalPort = entry->lockedLocalPort;
        in.pinnedLocalPort = entry->pinnedLocalPort;
        in.currentSource = entry->currentSource;
        in.pendingLocalSwitchTarget = entry->pendingLocalSwitchTarget;
        in.systemSuspended = m_systemSuspended;
        in.inWakeGraceWindow = inWakeGrace;
        auto const otherHostOccupied = CollectOtherHostOccupiedPorts(*entry);
        in.pendingSwitchOwnedByOtherHost =
            entry->pendingLocalSwitchTarget.has_value()
            && otherHostOccupied.contains(*entry->pendingLocalSwitchTarget);

        EvalMeta meta{};
        meta.wakeGrace = inWakeGrace;

        if (entry->isAutoSoftDisconnected && !entry->pinnedDisplayKey.empty())
        {
            auto const probe =
                SystemDisplay::CcdSoftDisconnectManager::Instance().ProbeTargetAvailability(entry->pinnedDisplayKey);
            OffHostDisconnect::TargetAvailability mappedAvail = OffHostDisconnect::TargetAvailability::Available;
            switch (probe.state)
            {
            case SystemDisplay::TargetAvailabilityState::Available:
                mappedAvail = OffHostDisconnect::TargetAvailability::Available;
                break;
            case SystemDisplay::TargetAvailabilityState::Unavailable:
                mappedAvail = OffHostDisconnect::TargetAvailability::Unavailable;
                break;
            case SystemDisplay::TargetAvailabilityState::QueryFailed:
            default:
                mappedAvail = OffHostDisconnect::TargetAvailability::QueryFailed;
                break;
            }
            in.targetAvailability = mappedAvail;
            in.targetPhysicallyAvailable = (mappedAvail == OffHostDisconnect::TargetAvailability::Available);
            in.localTransportFamily = entry->pinnedTransportFamily;
            meta.avail = mappedAvail;
            meta.probeStatus = probe.lastStatus;
        }
        else if (!entry->hasPhysicalDisplay)
        {
            if (auto const* inactive = FindMatchedInactiveDisplay(*entry))
            {
                auto const inactiveCopy = *inactive;
                in.hasInactiveAvailableDisplay = true;
                in.inactiveAvailableDisplayKey = inactiveCopy.stableKey;
                in.inactiveDisplayActiveInDatabase = inactiveCopy.activeInDatabase;
                in.localTransportFamily = inactiveCopy.transportFamily;
                auto const supportedPorts = SupportedPortsFromMask(entry->supportedInputsMask);
                auto const trustedPort = ResolveTrustedInactiveLocalPort(
                    *entry,
                    inactiveCopy,
                    supportedPorts,
                    otherHostOccupied);
                in.inactiveLocalPortTrusted = trustedPort.has_value();
                if (trustedPort.has_value())
                {
                    in.lockedLocalPort = trustedPort;
                }
                else
                {
                    in.lockedLocalPort.reset();
                }
                meta.dbActive = inactiveCopy.activeInDatabase;
                if (!m_lastInactiveDisplayQueryOk)
                {
                    in.targetAvailability = OffHostDisconnect::TargetAvailability::QueryFailed;
                    in.targetPhysicallyAvailable = false;
                    meta.avail = OffHostDisconnect::TargetAvailability::QueryFailed;
                    meta.probeStatus = m_lastInactiveDisplayQueryStatus;
                }
                else
                {
                    in.targetAvailability = OffHostDisconnect::TargetAvailability::Available;
                    in.targetPhysicallyAvailable = true;
                    meta.avail = OffHostDisconnect::TargetAvailability::Available;
                }
            }
        }
        else
        {
            m_lastDeferredReconnectSigByMonitorId.erase(entry->profile.id);
            in.localTransportFamily = entry->physicalTransportFamily;
            meta.avail = OffHostDisconnect::TargetAvailability::Available;
        }

        bool const isQueryFailed = (meta.avail == OffHostDisconnect::TargetAvailability::QueryFailed);
        auto& prevQueryFailed = m_offHostQueryFailedByMonitorId[entry->profile.id];
        if (isQueryFailed && !prevQueryFailed)
        {
            prevQueryFailed = true;
            MiDisplay::AppLogger::Shared().Info(
                "OffHost target availability qfail(err=" + std::to_string(meta.probeStatus)
                    + ") monitor=" + entry->profile.id
                    + " softDisc=" + (entry->isAutoSoftDisconnected ? "1" : "0")
                    + " wakeGrace=" + (inWakeGrace ? "1" : "0"),
                MiDisplay::LogCategory::Topology);
        }
        else if (!isQueryFailed && prevQueryFailed)
        {
            prevQueryFailed = false;
            MiDisplay::AppLogger::Shared().Info(
                "OffHost target availability recovered monitor=" + entry->profile.id
                    + " avail=" + FormatTargetAvailabilityTag(meta.avail, meta.probeStatus),
                MiDisplay::LogCategory::Topology);
        }

        in.peerConfirmedActiveOnPeer = IsSmartMonitorConfirmedActiveOnPeer(*entry);
        meta.peerActive = in.peerConfirmedActiveOnPeer;
        evalMetaById[in.monitorId] = meta;
        inputs.push_back(std::move(in));
    }

    auto const actions = m_offHostCoordinator.Evaluate(
        nowMs,
        m_offHostAutoDisconnectEnabled,
        m_displays,
        inputs);

    SyncRustDisplaySyncDiagnostics(inputs, nowMs);

    bool topologyMutated = false;
    bool reconnectedAny = false;
    bool stateChanged = false;
    bool refreshedAfterReconnects = false;
    std::vector<std::shared_ptr<MonitorEntry>> unpluggedEntriesToReconcile;

    auto findSharedEntry = [this](std::string const& monitorId) -> std::shared_ptr<MonitorEntry> {
        for (auto const& item : m_monitors)
        {
            if (item->profile.id == monitorId) return item;
        }
        return nullptr;
    };

    auto formatOpLog = [&](
        char const* actionTag,
        uint64_t opSeq,
        MonitorEntry const& e,
        OffHostDisconnect::ReconnectReason reason,
        EvalMeta const& meta,
        SystemDisplay::CcdOperationDiagnostics const* ccd) -> std::string {
        std::ostringstream oss;
        oss << actionTag
            << " op=#" << opSeq
            << " monitor=" << e.profile.id
            << " reason=" << OffHostDisconnect::ReconnectReasonName(reason)
            << " online=" << (e.selection.IsOnline() ? 1 : 0)
            << " ble=" << (e.bleHealth.online ? 1 : 0)
            << " adb=" << (e.adbHealth.online ? 1 : 0)
            << " src=" << FormatOptInt(e.currentSource)
            << " lockedPort=" << FormatOptInt(e.lockedLocalPort)
            << " pinnedPort=" << FormatOptInt(e.pinnedLocalPort)
            << " pending=" << FormatOptInt(e.pendingLocalSwitchTarget)
            << " peerActive=" << (meta.peerActive ? 1 : 0)
            << " avail=" << FormatTargetAvailabilityTag(meta.avail, meta.probeStatus)
            << " dbActive=" << (meta.dbActive ? 1 : 0)
            << " wakeGrace=" << (meta.wakeGrace ? 1 : 0);
        if (ccd)
        {
            oss << " targetActiveAfter=" << (ccd->targetActiveAfter ? 1 : 0)
                << " ccd(ms=" << ccd->elapsedMs
                << ",branch=" << (ccd->branch.empty() ? "none" : ccd->branch)
                << ",status=" << ccd->lastStatus
                << ",paths=" << ccd->activePathsBefore << "->" << ccd->activePathsAfter
                << ",activeAfter=" << (ccd->targetActiveAfter ? 1 : 0)
                << ",qErr=" << ccd->queryStatus << ")";
        }
        return oss.str();
    };

    using ActionKind = OffHostDisconnect::ActionKind;
    for (auto const& act : actions)
    {
        auto entry = findSharedEntry(act.monitorId);
        if (!entry) continue;

        auto metaIt = evalMetaById.find(act.monitorId);
        EvalMeta const meta = (metaIt != evalMetaById.end()) ? metaIt->second : EvalMeta{};

        if (act.kind == ActionKind::Reconnect)
        {
            uint64_t const opSeq = ++m_offHostOpSeq;
            bool const isDetachedTakeover =
                (act.reconnectReason == OffHostDisconnect::ReconnectReason::DetachedTargetTakeover)
                || (act.reconnectReason == OffHostDisconnect::ReconnectReason::DetachedTargetUserSwitch);
            std::wstring const key = isDetachedTakeover
                ? act.displayKey
                : (!entry->pinnedDisplayKey.empty() ? entry->pinnedDisplayKey : act.displayKey);
            SystemDisplay::CcdOperationDiagnostics ccdDiag{};
            std::optional<int> expectedRot;
            std::unordered_set<std::wstring> excludedOffHost;
            if (std::string const localHostId = LocalPeerHostId(); !localHostId.empty())
            {
                expectedRot = DisplayConvergence::LookupExpectedRotation(
                    m_peerConfig.rememberedDisplayOrigins,
                    localHostId,
                    Util::WideToUtf8(key));
                if (!m_physicalTopology.mergedGroups.empty())
                {
                    auto const topoForExcl = BuildLocalPeerTopology();
                    auto const exclPlan = DisplayConvergence::ComputeLevelTriggeredDesiredDisplays(
                        m_physicalTopology,
                        localHostId,
                        topoForExcl,
                        m_peerTopology,
                        m_peerConfig.rememberedDisplayOrigins,
                        CollectPendingHardwareSwitchGroupIds(),
                        ConfirmedSwitchedGroupIdsForRevision(m_physicalTopology.revision));
                    for (auto const& normOff : exclPlan.excludedOffHostKeys)
                    {
                        std::wstring offW = Util::Utf8ToWide(normOff);
                        if (!OffHostDisconnect::Detail::DisplayKeysEqual(offW, key))
                        {
                            excludedOffHost.insert(std::move(offW));
                        }
                    }
                }
            }
            bool const ok = isDetachedTakeover
                ? SystemDisplay::CcdSoftDisconnectManager::Instance().EnsureTargetActive(
                      key, &ccdDiag, expectedRot, excludedOffHost)
                : SystemDisplay::CcdSoftDisconnectManager::Instance().SoftReconnect(
                      key, &ccdDiag, expectedRot, excludedOffHost);
            std::string const logLine = formatOpLog(
                ok ? "OffHost Reconnect ok" : "OffHost Reconnect deferred",
                opSeq,
                *entry,
                act.reconnectReason,
                meta,
                &ccdDiag);
            if (ok)
            {
                m_lastDeferredReconnectSigByMonitorId.erase(entry->profile.id);
                m_lastSoftReconnectAtMs = MonotonicNowMs();
                if (entry->isAutoSoftDisconnected)
                {
                    auto restoredPort = entry->pinnedLocalPort;
                    ClearEntrySoftDisconnectPin(*entry);
                    if (!entry->lockedLocalPort.has_value() && restoredPort.has_value())
                    {
                        entry->lockedLocalPort = restoredPort;
                    }
                }
                m_offHostCoordinator.NotifyReconnectSucceeded(entry->profile.id);
                topologyMutated = true;
                reconnectedAny = true;
                stateChanged = true;
                MiDisplay::AppLogger::Shared().Info(logLine, MiDisplay::LogCategory::Topology);
            }
            else
            {
                std::string const deferredSig =
                    std::string(OffHostDisconnect::ReconnectReasonName(act.reconnectReason))
                    + "|" + (ccdDiag.branch.empty() ? std::string("none") : ccdDiag.branch)
                    + "|" + std::to_string(ccdDiag.lastStatus)
                    + "|" + std::to_string(ccdDiag.queryStatus);
                auto& lastSig = m_lastDeferredReconnectSigByMonitorId[entry->profile.id];
                if (lastSig != deferredSig)
                {
                    lastSig = deferredSig;
                    MiDisplay::AppLogger::Shared().Info(logLine, MiDisplay::LogCategory::Topology);
                }
                else
                {
                    MiDisplay::AppLogger::Shared().Debug(logLine, MiDisplay::LogCategory::Topology);
                }
            }
        }
        else if (act.kind == ActionKind::DropPhysicalUnplug)
        {
            uint64_t const opSeq = ++m_offHostOpSeq;
            std::string const logLine = formatOpLog(
                "OffHost DropPhysicalUnplug",
                opSeq,
                *entry,
                act.reconnectReason,
                meta,
                nullptr);
            std::wstring const key = !entry->pinnedDisplayKey.empty() ? entry->pinnedDisplayKey : act.displayKey;
            SystemDisplay::CcdSoftDisconnectManager::Instance().ForgetDisconnected(key);
            ClearEntrySoftDisconnectPin(*entry);
            m_lastDeferredReconnectSigByMonitorId.erase(entry->profile.id);
            m_offHostCoordinator.NotifyReconnectSucceeded(entry->profile.id);
            entry->lockedLocalPort.reset();
            entry->lastClaimedPort.reset();
            entry->lastPortHostClaimAt = {};
            stateChanged = true;
            unpluggedEntriesToReconcile.push_back(entry);
            MiDisplay::AppLogger::Shared().Info(logLine, MiDisplay::LogCategory::Topology);
        }
        else if (act.kind == ActionKind::Disconnect)
        {
            if (topologyMutated && !refreshedAfterReconnects)
            {
                auto liveDisplays = EnumerateSortedDisplays();
                if (!liveDisplays.empty())
                {
                    m_displays = std::move(liveDisplays);
                    (void)DisplayConvergence::EvaluateOsDisplayChange(
                        m_displayWriteGate,
                        BuildObservedActiveRotations(),
                        /*suppressionWindowActive=*/true);
                    RefreshDdcDisplayKeyMap();
                    ClearCalibrationDragTopologyCache();
                }
                RefreshInactiveAvailableDisplays();
                ApplyDisplayMapping();
                refreshedAfterReconnects = true;
            }

            std::wstring const keyToPin = !entry->physicalDisplayKey.empty() ? entry->physicalDisplayKey : act.displayKey;
            if (keyToPin.empty()) continue;

            // 二次确认至少仍有 1 块其他活跃物理屏（防止同批状态漂移）
            size_t otherActiveCount = 0;
            for (auto const& disp : m_displays)
            {
                if (!OffHostDisconnect::Detail::DisplayKeysEqual(disp.stableKey, keyToPin))
                {
                    ++otherActiveCount;
                }
            }
            if (otherActiveCount < 1) continue;

            auto const transportToPin = entry->physicalTransportFamily;
            auto const portToPin = act.localPort.has_value() ? act.localPort : entry->lockedLocalPort;
            if (!portToPin.has_value()) continue;
            std::wstring const sysNameToPin = entry->systemName;
            bool const portraitToPin = entry->isPortrait;

            uint64_t const opSeq = ++m_offHostOpSeq;
            RestoreGamma(*entry);
            SystemDisplay::CcdOperationDiagnostics ccdDiag{};
            if (SystemDisplay::CcdSoftDisconnectManager::Instance().SoftDisconnect(keyToPin, &ccdDiag))
            {
                entry->isAutoSoftDisconnected = true;
                entry->pinnedDisplayKey = keyToPin;
                entry->pinnedSystemName = sysNameToPin;
                entry->pinnedIsPortrait = portraitToPin;
                entry->pinnedTransportFamily = transportToPin;
                entry->pinnedLocalPort = portToPin;
                entry->lockedLocalPort = portToPin;
                m_lastDeferredReconnectSigByMonitorId.erase(entry->profile.id);
                m_offHostCoordinator.NotifyDisconnectSucceeded(entry->profile.id);
                topologyMutated = true;
                stateChanged = true;
                MiDisplay::AppLogger::Shared().Info(
                    formatOpLog("OffHost Disconnect ok", opSeq, *entry, act.reconnectReason, meta, &ccdDiag),
                    MiDisplay::LogCategory::Topology);
            }
            else
            {
                MiDisplay::AppLogger::Shared().Warn(
                    formatOpLog("OffHost Disconnect rejected", opSeq, *entry, act.reconnectReason, meta, &ccdDiag),
                    MiDisplay::LogCategory::Topology);
            }
        }
    }

    if (topologyMutated)
    {
        ArmSwitchOsLayoutSuppression(6000ULL);
        auto liveDisplays = EnumerateSortedDisplays();
        if (!liveDisplays.empty())
        {
            m_displays = std::move(liveDisplays);
            (void)DisplayConvergence::EvaluateOsDisplayChange(
                m_displayWriteGate,
                BuildObservedActiveRotations(),
                /*suppressionWindowActive=*/true);
            RefreshDdcDisplayKeyMap();
            ClearCalibrationDragTopologyCache();
        }
        RefreshInactiveAvailableDisplays();
        ApplyDisplayMapping();
        // 此处已抢先刷新 m_displays，300ms 后的 WM_DISPLAYCHANGE -> RefreshPhysicalDisplays 将算出
        // displaysChanged == false 而吞掉双机同步；因此必须在这里立即把新拓扑同步给对端。
        // 自动软断开/恢复绝非用户调整 OS 屏幕排列：使用 refreshLocalPositionsFromOs = false 保护已校准对端屏不被推飞！
        if (m_initialized)
        {
            ReconcileAllPortHosts(false);
            ReconcileLevelTriggeredActiveDisplays("offhost_reconcile");
            SyncLocalOsLayoutChangeToUnified(/*refreshLocalPositionsFromOs=*/false, "offhost_reconcile");
            m_pendingOsProjectionAfterConvergence = true;
            if (m_osProjectionPendingSinceMs == 0)
            {
                m_osProjectionPendingSinceMs = MonotonicNowMs();
            }
            ScheduleOrRunConvergedOsProjection("offhost_reconcile");
            SyncSoftKvmContext();
            if (m_calibrationActive)
            {
                RefreshCalibrationOverlayAndKvm();
            }
            stateChanged = true;
        }
    }
    else if (m_initialized)
    {
        // 即便因防无头护栏拦截未发生 CCD 变更（topologyMutated == false），只要 Peer 真实可见拓扑签名变化
        // （如最后一块物理屏切往 Mac 或从 Mac 切回），仍须立即同步对端拓扑/布局、刷新 Soft KVM 与本地画布。
        auto const currentTopo = BuildLocalPeerTopology();
        auto const currentSig = BuildPeerTopologyVisibilitySignature(currentTopo);
        if (currentSig != m_lastPublishedPeerTopologySig)
        {
            m_lastPublishedPeerTopologySig = currentSig;
            SyncLocalOsLayoutChangeToUnified(/*refreshLocalPositionsFromOs=*/false, "offhost_reconcile");
            SyncSoftKvmContext();
            if (m_calibrationActive)
            {
                RefreshCalibrationOverlayAndKvm();
            }
            stateChanged = true;
        }
    }

    for (auto const& unplugged : unpluggedEntriesToReconcile)
    {
        ReconcilePortHostForEntry(unplugged, false);
    }

    if (reconnectedAny && m_initialized && m_offHostAutoDisconnectEnabled && m_dispatch)
    {
        bool hasOtherWaitingOffHost = false;
        for (auto const& other : m_monitors)
        {
            if (other->isSyntheticExternal || other->isAutoSoftDisconnected || !other->hasPhysicalDisplay) continue;
            if (!other->selection.IsOnline() || !other->lockedLocalPort.has_value() || !other->currentSource.has_value()) continue;
            if (BleProtocol::IsValidSourceId(*other->currentSource) && *other->currentSource != *other->lockedLocalPort)
            {
                hasOtherWaitingOffHost = true;
                break;
            }
        }
        if (hasOtherWaitingOffHost)
        {
            auto weakSelf = weak_from_this();
            m_dispatch([weakSelf] {
                if (auto self = weakSelf.lock())
                {
                    self->ReconcileOffHostDisconnect();
                }
            });
        }
    }

    if (OnScheduleOffHostTimer)
    {
        auto nextDelay = m_offHostCoordinator.NextWakeupDelayMs(MonotonicNowMs());
        if (nextDelay.has_value())
        {
            uint32_t clamped = static_cast<uint32_t>(std::min<uint64_t>(*nextDelay, 60000ULL));
            OnScheduleOffHostTimer(clamped);
        }
        else
        {
            OnScheduleOffHostTimer(std::nullopt);
        }
    }

    UpdateRuntimeDiagnosticSummary();

    if (stateChanged)
    {
        Notify();
    }
        }
        if (!m_reconcileOffHostPending || m_shutdownPrepared)
        {
            break;
        }
    }
    m_reconcileOffHostPending = false;
}

bool AppState::CanRebuildDisplayTopology() const
{
    return SystemDisplay::CcdSoftDisconnectManager::Instance().TrackedCount() > 0
        || !m_manualSoftDisconnectedKeys.empty()
        || !m_inactiveAvailableDisplays.empty();
}

bool AppState::RebuildDisplayTopology()
{
    auto& ccd = SystemDisplay::CcdSoftDisconnectManager::Instance();
    ccd.RestoreAll();
    LONG const status = ::SetDisplayConfig(
        0, nullptr, 0, nullptr, SDC_APPLY | SDC_USE_DATABASE_CURRENT);
    bool const ok = (status == ERROR_SUCCESS);
    for (auto it = m_manualSoftDisconnectedKeys.begin(); it != m_manualSoftDisconnectedKeys.end(); )
    {
        if (ok || !ccd.IsSoftDisconnected(*it))
        {
            m_manualSoftDisconnectedNames.erase(*it);
            it = m_manualSoftDisconnectedKeys.erase(it);
        }
        else
        {
            ++it;
        }
    }
    m_lastSoftReconnectAtMs = MonotonicNowMs();
    MiDisplay::AppLogger::Shared().Info(
        "RebuildDisplayTopology: SetDisplayConfig(SDC_USE_DATABASE_CURRENT) status="
            + std::to_string(status),
        MiDisplay::LogCategory::Topology);
    RefreshPhysicalDisplays();
    Notify();
    return ok;
}

bool AppState::CanStartScreenCalibration() const
{
    if (m_displays.size() >= 2)
    {
        return true;
    }
    if (!m_peerState.controlConnected)
    {
        return false;
    }
    return m_peerConfig.unifiedLayout.displays.size() >= 2;
}

bool AppState::IsLocalSeamWarpEnabled() const
{
    return m_localSeamWarpEnabled;
}

bool AppState::IsLocalSeamWarpRecommended() const
{
    return m_localSeamWarpRecommended;
}

std::optional<PeerProtocol::UnifiedWorkspaceLayout> AppState::CurrentUnifiedLayout() const
{
    auto filterInactive = [&](PeerProtocol::UnifiedWorkspaceLayout layout) -> PeerProtocol::UnifiedWorkspaceLayout {
        auto localTopo = BuildLocalPeerTopology();
        std::unordered_set<std::string> inactiveIds;
        for (auto const& d : localTopo.displays)
        {
            if (!d.isActive)
            {
                inactiveIds.insert(localTopo.hostId + "|" + d.displayKey);
            }
        }
        if (m_peerTopology.has_value())
        {
            for (auto const& d : m_peerTopology->displays)
            {
                if (!d.isActive)
                {
                    inactiveIds.insert(m_peerTopology->hostId + "|" + d.displayKey);
                }
            }
        }
        if (!inactiveIds.empty())
        {
            layout.displays.erase(
                std::remove_if(layout.displays.begin(), layout.displays.end(),
                    [&](PeerProtocol::UnifiedDisplayPlacement const& p) {
                        return inactiveIds.contains(p.hostId + "|" + p.displayKey);
                    }),
                layout.displays.end());
        }
        return layout;
    };

    if (!m_peerConfig.unifiedLayout.IsEmpty())
    {
        return filterInactive(m_peerConfig.unifiedLayout);
    }
    if (m_displays.empty())
    {
        return std::nullopt;
    }
    auto localTopo = BuildLocalPeerTopology();
    auto synthesized = PeerLayout::SynthesizeOrMergeUnifiedLayout(
        std::nullopt, localTopo, m_peerTopology, 0, true, &m_peerConfig.rememberedDisplayOrigins, &m_physicalTopology);
    if (synthesized.IsEmpty())
    {
        return std::nullopt;
    }
    return filterInactive(std::move(synthesized));
}

std::string AppState::LocalPeerHostId() const
{
    return !m_peerConfig.localHostId.empty() ? m_peerConfig.localHostId : m_hostId;
}

bool AppState::IsPeerControlConnected() const
{
    return m_peerState.controlConnected;
}

void AppState::PrepareForShutdown()
{
    if (m_shutdownPrepared) return;
    m_shutdownPrepared = true;
    ++m_osProjectionTimerGeneration;
    m_pendingOsProjectionAfterConvergence = false;
    m_osProjectionPendingSinceMs = 0;
    if (m_handoff) m_handoff->Cancel();

    m_calibrationActive = false;
    m_calibrationActiveAtomic.store(false, std::memory_order_release);
    ClearCalibrationBaseline();

    // 1. 0~10ms 内优先无条件解锁光标并还原所有 Gamma 消隐、Tier 4 Alpha 遮罩与 CCD 软断开显示拓扑，
    //    绝不让任何后续停流卡顿或看门狗强杀把黑屏/锁光标残留给用户
    SoftKvm::Engine::EmergencyUnlockCursorAtomic();
    SystemDisplay::GammaBlanker::Instance().RestoreAll();
    AlphaDimmingOverlay::OverlayManager::Instance().RestoreAll();
    SystemDisplay::CcdSoftDisconnectManager::Instance().RestoreAll();

    FlushMouseSpeedChanges(true);
    // Keep both transports alive through the bounded release and verified rollback.
    if (m_handoffThread.joinable()) m_handoffThread.join();
    m_handoff.reset();
    if (m_clipSync)
    {
        m_clipSync->Stop();
    }
    if (m_peerLink)
    {
        m_peerLink->AttachSynergyBridge(nullptr);
    }
    if (m_softKvm)
    {
        m_softKvm->SetRustDdcExecuteCallback({});
        m_softKvm->Stop();
    }
    SoftKvm::Engine::EmergencyUnlockCursorAtomic();
    if (m_peerLink)
    {
        m_peerLink->Stop();
    }
    if (m_audioEngine)
    {
        m_audioEngine->Stop();
    }
    // 严格先停 SoftKvm 与 PeerLink，再销毁校准浮层线程，避免停机窗口期内在途回调重入浮层
    if (m_calibrationOverlay)
    {
        m_calibrationOverlay->Stop();
    }

    StopLocalSeamWarpMouseHook();
    StopAudioOutputNotificationWatcher();

    m_manualSoftDisconnectedKeys.clear();
    m_manualSoftDisconnectedNames.clear();
    for (auto const& entry : m_monitors)
    {
        if (entry->isAutoSoftDisconnected)
        {
            auto restoredPort = entry->pinnedLocalPort;
            ClearEntrySoftDisconnectPin(*entry);
            if (!entry->lockedLocalPort.has_value() && restoredPort.has_value())
            {
                entry->lockedLocalPort = restoredPort;
            }
        }
    }

    // 2. 本会话软熄屏的显示器：尽力恢复非零背光（记忆值与 10% 取较大者），同时尽力清理本机端口 OS 租约
    struct WakeJob
    {
        std::wstring address;
        int level;
    };
    std::vector<WakeJob> adbJobs;
    std::vector<std::wstring> adbClearHosts;
    bool bleSent = false;
    for (auto const& entry : m_monitors)
    {
        // 2a. 尽力释放本机在显示器上持有的端口 OS 租约（避免退出后图标残留至 45s TTL 过期）
        if ((entry->publishedPortHostLease || entry->lockedLocalPort.has_value()) && !m_hostId.empty())
        {
            if (entry->bleHealth.online && !entry->blePortHostUnsupported && m_bleManager)
            {
                m_bleManager->Send(entry->profile.id, BleProtocol::Command::PortHostClear(0, m_hostId), {});
                bleSent = true;
            }
            else if (auto address = entry->profile.NormalizedAdbAddress(); address && entry->profile.HasValidAdb())
            {
                adbClearHosts.push_back(*address);
            }
            entry->lockedLocalPort.reset();
            entry->publishedPortHostLease = false;
        }

        if (!entry->isScreenOff) continue;
        int level = std::clamp(
            std::max(Brightness::kWakeBacklightLevel, entry->lastKnownBacklight), 1, 100);
        ++entry->backlightWriteToken;
        entry->screenOff.Reset();
        entry->isScreenOff = false;
        entry->backlight = level;
        if (entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc && m_ddcManager && !entry->gdiDeviceName.empty())
        {
            m_ddcManager->SetBrightnessSyncForShutdown(entry->gdiDeviceName, level, entry->ddcBrightness.maxValue);
            continue;
        }
        if (!entry->selection.primary) continue;

        if (*entry->selection.primary == BleProtocol::TransportKind::Bluetooth && m_bleManager)
        {
            m_bleManager->Send(entry->profile.id, BleProtocol::Command::Backlight(level), {});
            bleSent = true;
        }
        else if (auto address = entry->profile.NormalizedAdbAddress())
        {
            adbJobs.push_back({ *address, level });
        }
    }

    if (m_ddcManager)
    {
        m_ddcManager->Shutdown();
    }

    if (adbJobs.empty() && adbClearHosts.empty() && !bleSent) return;

    auto pending = std::make_shared<std::atomic<int>>(static_cast<int>(adbJobs.size() + adbClearHosts.size()));
    for (auto const& job : adbJobs)
    {
        try
        {
            std::thread([job, pending] {
                try
                {
                    Mtk::SetBacklight(job.address, job.level);
                }
                catch (...)
                {
                }
                --(*pending);
            }).detach();
        }
        catch (...)
        {
            --(*pending);
        }
    }
    for (auto const& clearAddr : adbClearHosts)
    {
        std::string hostId = m_hostId;
        try
        {
            std::thread([clearAddr, hostId, pending] {
                try
                {
                    auto combinedWide = Adb::Shell(
                        clearAddr,
                        L"cat /proc/uptime; echo ___MIDISPLAY_SEP___; settings get global midisplay_port_hosts",
                        1200);
                    if (combinedWide)
                    {
                        std::string combined = Util::WideToUtf8(*combinedWide);
                        static constexpr std::string_view kSep = "___MIDISPLAY_SEP___";
                        auto pos = combined.find(kSep);
                        if (pos != std::string::npos)
                        {
                            auto uptime = PortHostSync::ParseUptimeSeconds(std::string_view(combined.data(), pos));
                            if (uptime)
                            {
                                auto existing = PortHostSync::ParseSettingsGlobal(
                                    std::string_view(combined.data() + pos + kSep.size(), combined.size() - (pos + kSep.size())),
                                    *uptime);
                                auto cleared = PortHostSync::ApplyClearToLeases(existing, 0, hostId, *uptime);
                                std::string encoded = PortHostSync::SerializeSettingsGlobal(cleared);
                                Adb::Shell(clearAddr, L"settings put global midisplay_port_hosts " + Util::Utf8ToWide(encoded), 1200);
                            }
                        }
                    }
                }
                catch (...)
                {
                }
                --(*pending);
            }).detach();
        }
        catch (...)
        {
            --(*pending);
        }
    }

    // 限时等待（退出路径不能被慢速 ADB 无限拖住）；BLE 写入为异步，给传输留出短暂窗口
    bool hasAdbWork = !adbJobs.empty() || !adbClearHosts.empty();
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(hasAdbWork ? 1500 : 300);
    while (pending->load() > 0 && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (bleSent && !hasAdbWork)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
}

// =============================================================================
// Peer Link 双机协同、多机物理毫米拓扑同步与双向 DDC 中继
// =============================================================================

void AppState::StartPeerLink()
{
    if (m_peerLink)
    {
        return;
    }
    m_peerConfig = Config::LoadPeerLinkConfig();
    if (m_peerConfig.physicalTopology.has_value() && !m_peerConfig.physicalTopology->IsEmpty())
    {
        m_physicalTopology = *m_peerConfig.physicalTopology;
    }
    else if (m_peerConfig.unifiedLayout.physicalTopology.has_value()
             && !m_peerConfig.unifiedLayout.physicalTopology->IsEmpty())
    {
        m_physicalTopology = *m_peerConfig.unifiedLayout.physicalTopology;
        m_peerConfig.physicalTopology = m_physicalTopology;
    }
    else
    {
        m_physicalTopology = PeerProtocol::PhysicalTopologyConfig{};
    }
    bool needSave = Config::RawPeerLinkConfigHasInvalidDisplayKeys();
    if (!m_peerConfig.HasLocalIdentity())
    {
        m_peerConfig.localHostId = Config::GenerateId();
        needSave = true;
    }
    if (m_peerConfig.IsPaired() && !m_physicalTopology.mergedGroups.empty())
    {
        if (auto migrated = PhysicalTopology::ImportLegacyDisplayNames(
                m_physicalTopology, Config::LoadDisplayAliases(), LocalPeerHostId(),
                m_peerConfig.trustedPeer->peerHostId))
        {
            m_physicalTopology = std::move(*migrated);
            m_peerConfig.physicalTopology = m_physicalTopology;
            m_peerConfig.unifiedLayout.physicalTopology = m_physicalTopology;
            needSave = true;
        }
    }
    m_lastReconciledTopologyRevision = m_physicalTopology.revision;
    SeedKnownDisplayRotationsFromCanonicalOrigins();
    if (m_peerConfig.unifiedLayout.IsEmpty() && !m_displays.empty())
    {
        auto localTopo = BuildLocalPeerTopology();
        m_peerConfig.unifiedLayout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            std::nullopt, localTopo, std::nullopt, 0, true, &m_peerConfig.rememberedDisplayOrigins, &m_physicalTopology);
        PeerProtocol::RecordInitialDisplayConstantsIfMissing(
            m_peerConfig.rememberedDisplayOrigins,
            m_peerConfig.unifiedLayout,
            &m_physicalTopology);
        SeedKnownDisplayRotationsFromCanonicalOrigins();
        needSave = true;
    }
    else if (!m_displays.empty() && SanitizeUnifiedLayoutAgainstLocalTopology())
    {
        // 磁盘上的陈旧多屏布局已按当前真实本机拓扑清洗（Sanitize 内部已持久化 unifiedLayout）
        needSave = true;
    }
    if (needSave)
    {
        Config::SavePeerLinkConfig(m_peerConfig);
    }

    // 在启动网络线程之前固定 Manager 的生命周期。托盘窗口随后再注册监听器。
    if (!m_clipSync) m_clipSync = std::make_unique<ClipboardAndFileSync::Manager>();
    m_peerLink = std::make_unique<PeerLink::Manager>();
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;

    PeerLink::Callbacks cbs{};
    cbs.onStateChanged = [weakSelf, dispatch](PeerLink::StateSnapshot const& snap) {
        dispatch([weakSelf, snap]() {
            if (auto self = weakSelf.lock(); self && !self->m_shutdownPrepared)
            {
                // 网络线程异步排入的旧快照不得把已经更换的连接回退到上一代。
                if (!self->m_peerLink->IsCurrentSession(false, snap.controlSessionGeneration)
                    || !self->m_peerLink->IsCurrentSession(true, snap.bulkSessionGeneration))
                    self->HandlePeerStateChanged(self->m_peerLink->GetStateSnapshot());
                else
                    self->HandlePeerStateChanged(snap);
            }
        });
    };
    cbs.onControlMessage = [weakSelf, dispatch](
        PeerProtocol::PeerMessageType msgType,
        uint16_t streamId,
        std::vector<uint8_t> const& payload,
        uint64_t session) {
        // Soft KVM 直接进入低延迟输入引擎，避免 0x32 高频鼠标/键盘帧经托盘 UI 队列排队抖动
        if (msgType == PeerProtocol::PeerMessageType::KvmCrossEnter
            || msgType == PeerProtocol::PeerMessageType::KvmCrossLeave
            || msgType == PeerProtocol::PeerMessageType::KvmInputBatch
            || msgType == PeerProtocol::PeerMessageType::KvmKeyUpSweep
            || msgType == PeerProtocol::PeerMessageType::KvmEdgeGlow
            || msgType == PeerProtocol::PeerMessageType::KvmControlSync)
        {
            if (auto self = weakSelf.lock())
            {
                if (self->m_softKvm)
                {
                    if (msgType == PeerProtocol::PeerMessageType::KvmEdgeGlow
                        && (!self->m_peerLink || !self->m_peerLink->IsCurrentSession(false, session))) return;
                    self->m_softKvm->HandleControlMessage(msgType, payload);
                }
            }
            return;
        }
        // 双向跨设备文件拖拽 0x2B DragSessionSync：在 PeerLink Control 读线程直通先交给 SoftKvm::Engine，
        // 保证与紧随其后的 0x30 KvmCrossEnter / 0x31 KvmCrossLeave 严格 FIFO 保序（无竞态）；
        // 若非反向拖拽动作（正向受控端入站拖拽），继续派发至托盘线程交由 ClipboardAndFileSync 处理。
        if (msgType == PeerProtocol::PeerMessageType::DragSessionSync)
        {
            bool handledByKvm = false;
            if (auto self = weakSelf.lock())
            {
                if (self->m_softKvm)
                {
                    handledByKvm = self->m_softKvm->HandleDragSessionSync(payload);
                }
            }
            if (handledByKvm)
            {
                return;
            }
        }
        // 方案 #1 实屏校准 0x15 CalibrationCursorSync（16B 二进制 60Hz）：直通低延迟浮层线程，零托盘排队抖动
        if (msgType == PeerProtocol::PeerMessageType::CalibrationCursorSync)
        {
            if (auto self = weakSelf.lock())
            {
                self->HandleRemoteCalibrationCursorSync(payload);
            }
            return;
        }
        if (msgType == PeerProtocol::PeerMessageType::DisplayHandoff)
        {
            if (!session || streamId || payload.empty() || payload.size() > DisplayHandoff::kMaxPayload) return;
            auto frame = DisplayHandoff::Decode(
                std::string_view(reinterpret_cast<char const*>(payload.data()), payload.size()));
            if (frame) dispatch([weakSelf, session, f = std::move(*frame)] {
                if (auto app = weakSelf.lock(); app && session == app->m_handoffSession)
                    app->ReceiveHandoff(f);
            });
            return;
        }
        if (msgType == PeerProtocol::PeerMessageType::DisplayIdentify)
        {
            if (!session || streamId || payload.empty() || payload.size() > DisplayIdentify::kMaxPayload) return;
            auto targets = PeerProtocol::ParseDisplayIdentify(
                std::string_view(reinterpret_cast<char const*>(payload.data()), payload.size()));
            if (!targets) return;
            dispatch([weakSelf, session, targets = std::move(*targets)] {
                auto app = weakSelf.lock();
                if (!app || session != app->m_displayIdentifySession || !app->CanIdentifyPeerDisplays()
                    || !app->OnDisplayIdentify) return;
                auto const local = app->BuildLocalPeerTopology();
                auto const accepted = DisplayIdentify::Incoming(targets, app->BuildResolvedPhysicalTopology(local),
                    app->m_peerState.peerHostId, local);
                // Receive-only: never call IdentifyDisplays (which could echo to the peer).
                if (!accepted.empty() && app->CanIdentifyPeerDisplays()) app->OnDisplayIdentify(accepted);
            });
            return;
        }
        bool const clipboard = msgType == PeerProtocol::PeerMessageType::ClipboardText
            || msgType == PeerProtocol::PeerMessageType::RemoteFileIndex;
        if (clipboard || msgType == PeerProtocol::PeerMessageType::TopologyHello)
        {
            auto self = weakSelf.lock();
            if (!self || !session) return;
            uint64_t const epoch = self->m_clipSync->ClipboardEnabledEpoch();
            // 关闭期间只转交水位。排队后才关闭或再次开启的消息也只能贡献水位。
            if (clipboard && !epoch)
            {
                auto clock = ClipboardSync::ParseClipboardClock(
                    std::string_view(reinterpret_cast<char const*>(payload.data()), payload.size()));
                if (clock) dispatch([weakSelf, session, clock = *clock]() {
                    if (auto app = weakSelf.lock(); app && !app->m_shutdownPrepared
                        && session == app->m_lastPeerControlSessionGen
                        && app->m_peerLink->IsCurrentSession(false, session))
                    {
                        app->m_clipSync->ObserveClock(clock);
                    }
                });
                return;
            }
            dispatch([weakSelf, session, epoch, clipboard, msgType, streamId, payload]() {
                auto app = weakSelf.lock();
                if (!app || app->m_shutdownPrepared || session != app->m_lastPeerControlSessionGen
                    || !app->m_peerLink->IsCurrentSession(false, session)) return;
                if (clipboard && epoch != app->m_clipSync->ClipboardEnabledEpoch())
                {
                    if (auto clock = ClipboardSync::ParseClipboardClock(
                            std::string_view(reinterpret_cast<char const*>(payload.data()), payload.size())))
                        app->m_clipSync->ObserveClock(*clock);
                    return;
                }
                app->HandlePeerControlMessage(msgType, streamId, payload);
            });
            return;
        }
        dispatch([weakSelf, msgType, streamId, payload]() {
            if (auto self = weakSelf.lock())
            {
                self->HandlePeerControlMessage(msgType, streamId, payload);
            }
        });
    };
    cbs.onBulkMessage = [weakSelf](
        PeerProtocol::PeerMessageType msgType,
        uint16_t streamId,
        std::vector<uint8_t> const& payload,
        uint64_t session) {
        // Bulk 大文件/大图片直接由 ClipboardAndFileSync 线程安全处理，避免阻塞托盘 UI 消息队列
        if (auto self = weakSelf.lock())
        {
            if (self->m_clipSync)
            {
                self->m_clipSync->HandleBulkMessage(msgType, streamId, payload, session);
            }
        }
    };
    cbs.onPairingSucceeded = [weakSelf, dispatch](PeerProtocol::TrustedPeerRecord const& peer) {
        dispatch([weakSelf, peer]() {
            if (auto self = weakSelf.lock())
            {
                self->HandlePeerPairingSucceeded(peer);
            }
        });
    };
    cbs.onPairingFailed = [weakSelf, dispatch](std::string const& err) {
        dispatch([weakSelf, err]() {
            if (auto self = weakSelf.lock())
            {
                self->HandlePeerPairingFailed(err);
            }
        });
    };
    cbs.onRemoteUnpaired = [weakSelf, dispatch]() {
        dispatch([weakSelf]() {
            if (auto self = weakSelf.lock())
            {
                self->HandlePeerRemoteUnpaired();
            }
        });
    };
    // 网卡插拔 / DHCP / APIPA / fe80:: 就绪（PeerLink 已做 ~500ms 防抖）：失效缓存并向对端补发最新 TopologyHello
    cbs.onLocalNetworkChanged = [weakSelf, dispatch]() {
        InvalidateAdvertisedEndpointsCache();
        dispatch([weakSelf]() {
            if (auto self = weakSelf.lock())
            {
                MiDisplay::AppLogger::Shared().Info(
                    "Local network change: refreshing advertised endpoints",
                    MiDisplay::LogCategory::Topology);
                self->SendPeerTopologyIfConnected();
                self->Notify();
            }
        });
    };

    std::string hostName = Config::LocalComputerNameUtf8();
    m_peerLink->Start(m_peerConfig, hostName, std::move(cbs));
    if (m_softKvm)
    {
        m_peerLink->AttachSynergyBridge(
            m_softKvm->ActiveBackend() == MiDisplay::Synergy::KvmEngineBackend::RustCoreV3
                ? m_softKvm->SynergyBridge()
                : nullptr);
    }
    m_peerState = m_peerLink->GetStateSnapshot();
    RefreshSystemMouseSpeed();
    SelectMouseSpeedPeer(m_peerState.paired ? m_peerState.peerHostId : std::string{});
}

int64_t AppState::CanonicalNowMs() const
{
    if (m_peerLink)
    {
        return m_peerLink->CanonicalNowMs(m_peerConfig.unifiedLayout.updatedAtMs);
    }
    int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return std::max(nowMs, m_peerConfig.unifiedLayout.updatedAtMs + 1);
}

PeerProtocol::PeerHostTopology AppState::BuildLocalPeerTopology() const
{
    PeerProtocol::PeerHostTopology topo{};
    topo.supportsDisplayIdentify = true;
    topo.supportsDisplayHandoff = true;
    topo.supportsRebuildProxy = true;
    topo.rawUnscaledMouseDeltaSupported = true;
    topo.systemMouseSpeedScale = m_systemMouseSpeedScale;
    if (m_peerState.controlConnected && m_mouseSpeedPeerId == m_peerState.peerHostId && m_crossMouseSpeed.IsValid())
        topo.crossMouseSpeed = m_crossMouseSpeed;
    topo.hostId = m_peerConfig.localHostId;
    topo.hostName = m_peerState.localHostName.empty()
        ? Config::LocalComputerNameUtf8()
        : m_peerState.localHostName;
    topo.os = "windows";
    // 上报本机控制 socket 的真实连接介质，供对端展示「本机有线/对端无线」等异构文案
    topo.localTransport = TransportTag(m_peerState.controlConnected
        ? m_peerState.activeLocalTransport
        : PeerLink::TransportKind::Unknown);
    // activeIsLinkLocal 由 PeerLink 同时覆盖 IPv4 169.254/16 与 IPv6 fe80::/10
    topo.localLinkLocal = m_peerState.controlConnected && m_peerState.activeIsLinkLocal;
    // 带内交换本机活跃物理网卡地址（有线优先、IPv6 fe80:: 在前），供对端发起有线主动升轨
    topo.advertisedEndpoints = LocalAdvertisedEndpoints();

    int activeCount = 0;
    std::unordered_set<std::string> emittedKeys;
    std::unordered_set<std::string> emittedKeysLower;
    auto toLowerAscii = [](std::string_view src) -> std::string {
        std::string out;
        out.reserve(src.size());
        for (char ch : src)
        {
            out.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch);
        }
        return out;
    };
    auto const displayAliases = Config::LoadDisplayAliases();
    auto resolveAliasName = [&](std::string const& keyUtf8, bool isBuiltin) -> std::string {
        if (isBuiltin)
        {
            if (auto it = displayAliases.find("builtin"); it != displayAliases.end() && !it->second.empty())
            {
                return it->second;
            }
        }
        if (keyUtf8.empty()) return {};
        if (auto it = displayAliases.find(keyUtf8); it != displayAliases.end() && !it->second.empty())
        {
            return it->second;
        }
        std::string const targetLower = toLowerAscii(keyUtf8);
        for (auto const& [aliasK, aliasV] : displayAliases)
        {
            if (!aliasV.empty() && toLowerAscii(aliasK) == targetLower)
            {
                return aliasV;
            }
        }
        return {};
    };
    auto transportFamilyToWire = [](SystemDisplay::DisplayTransportFamily tf) -> std::string {
        switch (tf)
        {
        case SystemDisplay::DisplayTransportFamily::Hdmi: return "hdmi";
        case SystemDisplay::DisplayTransportFamily::Dp: return "dp";
        default: return {};
        }
    };
    for (auto const& disp : m_displays)
    {
        PeerProtocol::PeerDisplayDescriptor d{};
        d.displayKey = Util::WideToUtf8(disp.stableKey);
        d.name = Util::WideToUtf8(disp.friendlyName.empty() ? disp.gdiDeviceName : disp.friendlyName);
        d.pnpId = Util::WideToUtf8(disp.EdidHardwareId());
        d.serialNumber = disp.edidSerialNumber;
        d.manufactureWeek = disp.manufactureWeek;
        d.manufactureYear = disp.manufactureYear;
        d.transportFamily = PeerProtocol::NormalizeDisplayTransportFamily(transportFamilyToWire(disp.transportFamily));
        d.boundsX = static_cast<double>(disp.bounds.left);
        d.boundsY = static_cast<double>(disp.bounds.top);
        d.boundsW = static_cast<double>((std::max)(1, disp.bounds.Width()));
        d.boundsH = static_cast<double>((std::max)(1, disp.bounds.Height()));
        d.pixelWidth = disp.pixelWidth > 0 ? disp.pixelWidth : (std::max)(1, disp.bounds.Width());
        d.pixelHeight = disp.pixelHeight > 0 ? disp.pixelHeight : (std::max)(1, disp.bounds.Height());
        d.refreshRateHz = disp.refreshRateHz > 0 ? disp.refreshRateHz : 0;
        double const ratioScale = (d.boundsW > 0.0 && d.pixelWidth > 0)
            ? (std::max)(1.0, static_cast<double>(d.pixelWidth) / d.boundsW)
            : 1.0;
        double const monitorDpiScale = QueryDpiScaleForDisplayRect(disp.bounds);
        d.scaleFactor = (std::max)(ratioScale, monitorDpiScale);
        d.rotationDegrees = SystemDisplay::NormalizeRotation(disp.rotationDegrees);
        auto [owMm, ohMm] = EffectiveDisplaySizeMm(disp);
        if (owMm > 0.0 && ohMm > 0.0)
        {
            d.orientedWidthMm = owMm;
            d.orientedHeightMm = ohMm;
        }
        else
        {
            d.orientedWidthMm = PeerLayout::SafeMmExtent(0.0, d.boundsW, d.scaleFactor);
            d.orientedHeightMm = PeerLayout::SafeMmExtent(0.0, d.boundsH, d.scaleFactor);
        }
        d.isActive = true;
        d.isBuiltin = disp.isBuiltin;
        d.isPrimary = disp.isPrimary;
        d.isSmartMonitor = disp.isSmartMonitor;
        if (disp.isBuiltin && m_hasBuiltinDisplay)
        {
            d.brightnessPercent = std::clamp(m_builtinBrightness, 0, 100);
        }

        bool matchedSmartMonitor = false;
        for (auto const& mon : m_monitors)
        {
            if (!mon->isSyntheticExternal
                && mon->hasPhysicalDisplay
                && OffHostDisconnect::Detail::DisplayKeysEqual(mon->physicalDisplayKey, disp.stableKey))
            {
                matchedSmartMonitor = true;
                d.isSmartMonitor = true;
                std::string const customSmartName = Util::WideToUtf8(EntryName(*mon));
                if (!customSmartName.empty())
                {
                    d.name = customSmartName;
                }
                d.smartMonitorId = BleProtocol::NormalizeDeviceId(mon->profile.bleDeviceId).value_or("");
                if (IsEntryOnline(*mon) && mon->lastKnownBacklight >= 0)
                {
                    d.brightnessPercent = mon->isScreenOff
                        ? 0
                        : std::clamp(static_cast<int>(std::lround(mon->backlight)), 0, 100);
                }

                OffHostDisconnect::MonitorEvaluationInput evalIn{};
                evalIn.monitorId = mon->profile.id;
                evalIn.isOnline = mon->selection.IsOnline();
                evalIn.hasPhysicalDisplay = mon->hasPhysicalDisplay;
                evalIn.physicalDisplayKey = mon->physicalDisplayKey;
                evalIn.isAutoSoftDisconnected = mon->isAutoSoftDisconnected;
                evalIn.pinnedDisplayKey = mon->pinnedDisplayKey;
                evalIn.lockedLocalPort = mon->lockedLocalPort;
                evalIn.pinnedLocalPort = mon->pinnedLocalPort;
                evalIn.currentSource = mon->currentSource;
                evalIn.pendingLocalSwitchTarget = mon->pendingLocalSwitchTarget;
                evalIn.peerConfirmedActiveOnPeer = IsSmartMonitorConfirmedActiveOnPeer(*mon);
                // 拆分「OS 防无头保活」与「Peer 真实可见活跃」：被切往异机或离线但对端实时佐证在用时标记 isActive = false
                d.isActive = OffHostDisconnect::IsDisplayVisiblyOnLocalHost(evalIn);
                break;
            }
        }
        if (!matchedSmartMonitor)
        {
            if (std::string const aliasName = resolveAliasName(d.displayKey, d.isBuiltin); !aliasName.empty())
            {
                d.name = aliasName;
            }
            for (auto const& mon : m_monitors)
            {
                if (mon->isSyntheticExternal && mon->physicalDisplayKey == disp.stableKey)
                {
                    d.supportsDdcInput = (mon->backendKind == SystemDisplay::DisplayBackendKind::Ddc && mon->ddcInputSupported);
                    d.anchoredVcp60 = static_cast<int>(mon->extPref.anchoredLocalInputCode.value_or(0));
                    if (IsEntryOnline(*mon) && mon->lastKnownBacklight >= 0)
                    {
                        d.brightnessPercent = mon->isScreenOff
                            ? 0
                            : std::clamp(static_cast<int>(std::lround(mon->backlight)), 0, 100);
                    }
                    else if (mon->extPref.cachedBrightness >= 0)
                    {
                        d.brightnessPercent = std::clamp(mon->extPref.cachedBrightness, 0, 100);
                    }
                    break;
                }
            }
        }
        if (d.isActive)
        {
            ++activeCount;
        }
        emittedKeys.insert(d.displayKey);
        emittedKeysLower.insert(toLowerAscii(d.displayKey));
        topo.displays.push_back(std::move(d));
    }
    topo.activeDisplayCount = activeCount;

    // 保留本机已软断开的物理显示器（isActive = false + 完整 EDID/物理尺寸/DDC 锚定端口元数据），供物理连接拓扑识别与恢复
    {
        std::unordered_map<std::string, uint16_t> ddcAnchorByKeyLower;
        for (auto const& pref : Config::LoadExternalDisplayPrefs())
        {
            if (pref.displayKey.empty()) continue;
            if (!pref.anchoredLocalInputCode.has_value() || *pref.anchoredLocalInputCode == 0) continue;
            ddcAnchorByKeyLower[toLowerAscii(pref.displayKey)] = *pref.anchoredLocalInputCode;
        }

        auto findCachedMeta = [&](std::wstring const& key) -> SystemDisplay::DisplayInfo const* {
            if (auto it = m_cachedDisplayMetaByKey.find(key); it != m_cachedDisplayMetaByKey.end())
            {
                return &it->second;
            }
            for (auto const& [k, v] : m_cachedDisplayMetaByKey)
            {
                if (OffHostDisconnect::Detail::DisplayKeysEqual(k, key))
                {
                    return &v;
                }
            }
            return nullptr;
        };

        auto appendSoftDisconnectedDesc = [&](
            std::wstring const& key,
            SystemDisplay::InactiveAvailableDisplay const* inactive,
            bool requireCurrentEvidence = false)
        {
            if (key.empty()) return;
            // A failed CCD query retains the previous list. Require a
            // successful query and the target's own physical dimensions.
            if (requireCurrentEvidence && (!m_lastInactiveDisplayQueryOk || !inactive
                || !(inactive->widthMm > 0.0 && inactive->heightMm > 0.0))) return;
            std::string keyUtf8 = Util::WideToUtf8(key);
            std::string keyLower = toLowerAscii(keyUtf8);
            if (keyUtf8.empty() || emittedKeysLower.contains(keyLower)) return;

            auto const* cached = requireCurrentEvidence ? nullptr : findCachedMeta(key);
            PeerProtocol::PeerDisplayDescriptor d{};
            d.displayKey = keyUtf8;
            if (cached != nullptr)
            {
                d.name = Util::WideToUtf8(!cached->friendlyName.empty() ? cached->friendlyName : cached->gdiDeviceName);
                d.pnpId = Util::WideToUtf8(cached->EdidHardwareId());
                d.serialNumber = cached->edidSerialNumber;
                d.manufactureWeek = cached->manufactureWeek;
                d.manufactureYear = cached->manufactureYear;
                d.transportFamily = PeerProtocol::NormalizeDisplayTransportFamily(transportFamilyToWire(cached->transportFamily));
                d.boundsX = static_cast<double>(cached->bounds.left);
                d.boundsY = static_cast<double>(cached->bounds.top);
                d.boundsW = static_cast<double>((std::max)(1, cached->bounds.Width()));
                d.boundsH = static_cast<double>((std::max)(1, cached->bounds.Height()));
                d.pixelWidth = cached->pixelWidth > 0 ? cached->pixelWidth : (std::max)(1, cached->bounds.Width());
                d.pixelHeight = cached->pixelHeight > 0 ? cached->pixelHeight : (std::max)(1, cached->bounds.Height());
                d.refreshRateHz = cached->refreshRateHz > 0 ? cached->refreshRateHz : 0;
                d.rotationDegrees = SystemDisplay::NormalizeRotation(cached->rotationDegrees);
                auto [owMm, ohMm] = EffectiveDisplaySizeMm(*cached);
                d.orientedWidthMm = owMm;
                d.orientedHeightMm = ohMm;
                d.isBuiltin = cached->isBuiltin;
                d.isSmartMonitor = cached->isSmartMonitor;
            }
            else
            {
                std::wstring fallbackName;
                if (auto it = m_manualSoftDisconnectedNames.find(key);
                    it != m_manualSoftDisconnectedNames.end() && !it->second.empty())
                {
                    fallbackName = it->second;
                }
                else if (inactive != nullptr && !inactive->friendlyName.empty())
                {
                    fallbackName = inactive->friendlyName;
                }
                else
                {
                    fallbackName = L"外接显示器";
                }
                d.name = Util::WideToUtf8(fallbackName);
                d.pnpId = Util::WideToUtf8(SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(key));
                if (inactive != nullptr)
                {
                    d.serialNumber = inactive->edidSerialNumber;
                    d.manufactureWeek = inactive->manufactureWeek;
                    d.manufactureYear = inactive->manufactureYear;
                    if (inactive->widthMm > 0.0 && inactive->heightMm > 0.0)
                    {
                        d.orientedWidthMm = inactive->widthMm;
                        d.orientedHeightMm = inactive->heightMm;
                    }
                    d.transportFamily = PeerProtocol::NormalizeDisplayTransportFamily(transportFamilyToWire(inactive->transportFamily));
                    d.isBuiltin = inactive->isBuiltin;
                    d.isSmartMonitor = inactive->isSmartMonitor;
                }
                else
                {
                    d.isSmartMonitor = SystemDisplay::SmartMonitorCatalog::IsSupportedSmartMonitor(key);
                }
            }
            if (d.transportFamily.empty() && inactive != nullptr)
            {
                d.transportFamily = PeerProtocol::NormalizeDisplayTransportFamily(transportFamilyToWire(inactive->transportFamily));
            }
            d.isActive = false;
            d.isPrimary = false;
            if (requireCurrentEvidence && !PhysicalTopology::HasInactiveInputEvidence(d)) return;

            bool matchedSoftSmart = false;
            for (auto const& mon : m_monitors)
            {
                if (!mon->isSyntheticExternal
                    && (OffHostDisconnect::Detail::DisplayKeysEqual(mon->pinnedDisplayKey, key)
                        || OffHostDisconnect::Detail::DisplayKeysEqual(mon->profile.linkedDisplayKey, key)))
                {
                    matchedSoftSmart = true;
                    d.isSmartMonitor = true;
                    std::string const customSmartName = Util::WideToUtf8(EntryName(*mon));
                    if (!customSmartName.empty())
                    {
                        d.name = customSmartName;
                    }
                    d.smartMonitorId = BleProtocol::NormalizeDeviceId(mon->profile.bleDeviceId).value_or("");
                    break;
                }
            }
            if (!matchedSoftSmart)
            {
                if (std::string const aliasName = resolveAliasName(d.displayKey, d.isBuiltin); !aliasName.empty())
                {
                    d.name = aliasName;
                }
            }
            // A topology-only observation must not enable a DDC relay
            // based on a previously saved input code.
            if (!requireCurrentEvidence && !d.isSmartMonitor)
            {
                if (auto it = ddcAnchorByKeyLower.find(keyLower); it != ddcAnchorByKeyLower.end() && it->second != 0)
                {
                    d.supportsDdcInput = true;
                    d.anchoredVcp60 = static_cast<int>(it->second);
                }
            }

            emittedKeys.insert(d.displayKey);
            emittedKeysLower.insert(std::move(keyLower));
            topo.displays.push_back(std::move(d));
        };

        for (auto const& key : m_manualSoftDisconnectedKeys)
        {
            SystemDisplay::InactiveAvailableDisplay const* matchedInactive = nullptr;
            for (auto const& inact : m_inactiveAvailableDisplays)
            {
                if (OffHostDisconnect::Detail::DisplayKeysEqual(inact.stableKey, key))
                {
                    matchedInactive = &inact;
                    break;
                }
            }
            appendSoftDisconnectedDesc(key, matchedInactive);
        }

        for (auto const& inact : m_inactiveAvailableDisplays)
        {
            // Older builds could drop the last reference to a connected input
            // when splitting a panel. Only report live, EDID-backed CCD targets
            // here. Leave the control panel and OS activation policy unchanged.
            appendSoftDisconnectedDesc(inact.stableKey, &inact, !ShouldRetainInactiveDisplay(inact));
        }
    }

    // 发布本机智能显示器物理端口声明（含软断开或持久库活跃且端口可信的孤儿屏），供对端 PeerLink 绕过 hw.unplugged 误剪除与异构/同构 Soft KVM 交接
    std::vector<PeerProtocol::PeerSmartPortClaim> rawClaims;
    for (auto const& mon : m_monitors)
    {
        if (mon->isSyntheticExternal) continue;
        auto normId = BleProtocol::NormalizeDeviceId(mon->profile.bleDeviceId);
        if (!normId.has_value() || normId->empty()) continue;

        std::optional<int> port;
        if (mon->hasPhysicalDisplay || mon->isAutoSoftDisconnected)
        {
            if (mon->lockedLocalPort.has_value() && BleProtocol::IsValidSourceId(*mon->lockedLocalPort))
            {
                port = mon->lockedLocalPort;
            }
            else if (mon->pinnedLocalPort.has_value() && BleProtocol::IsValidSourceId(*mon->pinnedLocalPort))
            {
                port = mon->pinnedLocalPort;
            }
        }
        else if (auto const* inactive = FindMatchedInactiveDisplay(*mon);
                 inactive != nullptr && inactive->activeInDatabase)
        {
            auto const supportedPorts = SupportedPortsFromMask(mon->supportedInputsMask);
            auto const otherHostOccupied = CollectOtherHostOccupiedPorts(*mon);
            port = ResolveTrustedInactiveLocalPort(*mon, *inactive, supportedPorts, otherHostOccupied);
        }
        if (!port.has_value()) continue;

        rawClaims.push_back(PeerProtocol::PeerSmartPortClaim{
            *normId,
            *port,
            "win",
            !mon->hasPhysicalDisplay
        });
    }
    topo.smartPortClaims = PeerProtocol::CanonicalizeSmartPortClaims(rawClaims);
    return topo;
}

void AppState::SendPeerTopologyIfConnected(uint64_t clipboardClockRequest, uint64_t clipboardClockReply)
{
    bool const clockExchange = clipboardClockRequest || clipboardClockReply;
    if (!clockExchange) SyncSoftKvmContext();
    else if (!m_peerLink || !m_lastPeerControlSessionGen
             || !m_peerLink->IsCurrentSession(false, m_lastPeerControlSessionGen)) return;
    auto topo = BuildLocalPeerTopology();
    if (!clockExchange) m_lastPublishedPeerTopologySig = BuildPeerTopologyVisibilitySignature(topo);
    if (!m_peerLink || !m_peerState.controlConnected) return;
    if (m_clipSync)
    {
        topo.clipboardClock = m_clipSync->ClockWatermark();
        topo.hasClipboardClock = true;
        topo.clipboardClockRequest = clipboardClockRequest;
        topo.clipboardClockReply = clipboardClockReply;
    }
    std::string json = PeerProtocol::SerializePeerHostTopology(topo);
    if (m_peerLink->SendTopologyHello(json, m_lastPeerControlSessionGen, m_peerState.peerHostId))
    {
        // A drag must not enumerate displays/adapters, change KVM state, or
        // resend clipboard handshake IDs. Keep only the last published base.
        topo.hasClipboardClock = false;
        topo.clipboardClock = topo.clipboardClockRequest = topo.clipboardClockReply = 0;
        m_lastSentMouseTopology = std::move(topo);
    }
}

void AppState::ArmSwitchOsLayoutSuppression(uint64_t durationMs)
{
    m_suppressOsLayoutPushUntilMs = std::max(m_suppressOsLayoutPushUntilMs, MonotonicNowMs() + durationMs);
}

std::unordered_map<std::string, int> AppState::BuildObservedActiveRotations() const
{
    std::unordered_map<std::string, int> observed;
    observed.reserve(m_displays.size());
    for (auto const& d : m_displays)
    {
        if (d.stableKey.empty()) continue;
        observed[Util::WideToUtf8(d.stableKey)] = PeerProtocol::NormalizeRotationDegrees(d.rotationDegrees);
    }
    return observed;
}

void AppState::SeedKnownDisplayRotationsFromCanonicalOrigins()
{
    std::string const localHostId = LocalPeerHostId();
    if (localHostId.empty() || m_peerConfig.rememberedDisplayOrigins.empty())
    {
        return;
    }
    auto& ccd = SystemDisplay::CcdSoftDisconnectManager::Instance();
    std::string const prefix = localHostId + "#";
    for (auto const& [originKey, origin] : m_peerConfig.rememberedDisplayOrigins)
    {
        if (origin.rotationDegrees < 0) continue;
        if (originKey.size() <= prefix.size()) continue;
        if (originKey.compare(0, prefix.size(), prefix) != 0) continue;
        std::string const displayKeyUtf8 = originKey.substr(prefix.size());
        if (displayKeyUtf8.empty()) continue;
        ccd.SetKnownDisplayRotation(
            Util::Utf8ToWide(displayKeyUtf8),
            PeerProtocol::NormalizeRotationDegrees(origin.rotationDegrees));
    }
}

void AppState::RecordConfirmedSwitchedGroupId(uint64_t revision, std::string const& groupId)
{
    if (groupId.empty()) return;
    if (m_confirmedSwitchedTopologyRevision != revision)
    {
        m_confirmedSwitchedTopologyRevision = revision;
        m_confirmedSwitchedGroupIds.clear();
    }
    m_confirmedSwitchedGroupIds.insert(groupId);
}

std::unordered_set<std::string> const& AppState::ConfirmedSwitchedGroupIdsForRevision(uint64_t revision) const
{
    static std::unordered_set<std::string> const kEmpty;
    if (m_confirmedSwitchedTopologyRevision != revision)
    {
        return kEmpty;
    }
    return m_confirmedSwitchedGroupIds;
}

std::unordered_set<std::string> AppState::CollectPendingHardwareSwitchGroupIds(
    std::unordered_set<std::string> const& extraDeferredGroupIds) const
{
    std::unordered_set<std::string> pending = extraDeferredGroupIds;
    for (auto const& [token, sw] : m_pendingLocalDdcSwitches)
    {
        (void)token;
        if (!sw.groupId.empty()) pending.insert(sw.groupId);
    }
    for (auto const& [reqId, relay] : m_pendingDdcRelays)
    {
        (void)reqId;
        if (!relay.groupId.empty()) pending.insert(relay.groupId);
    }
    for (auto const& [reqId, gid] : m_inflightIncomingDdcRelayGroupIdsByReqId)
    {
        (void)reqId;
        if (!gid.empty()) pending.insert(gid);
    }
    uint64_t const nowMs = MonotonicNowMs();
    for (auto it = m_incomingDdcHardGuardDeadlines.begin(); it != m_incomingDdcHardGuardDeadlines.end(); )
    {
        if (nowMs >= it->second)
        {
            it = m_incomingDdcHardGuardDeadlines.erase(it);
        }
        else
        {
            if (!it->first.empty()) pending.insert(it->first);
            ++it;
        }
    }
    if (!m_physicalTopology.mergedGroups.empty())
    {
        std::string const localHostId = LocalPeerHostId();
        auto const& confirmedSwitched = ConfirmedSwitchedGroupIdsForRevision(m_physicalTopology.revision);
        auto const resolved = BuildResolvedPhysicalTopology();
        auto isSmartGroup = [&](std::string const& groupId) -> bool {
            for (auto const& mon : resolved.monitors)
            {
                if ((mon.groupId.has_value() && *mon.groupId == groupId)
                    || mon.stableKey == ("grp:" + groupId))
                {
                    return mon.hardwareSwitchKind == PhysicalTopology::HardwareSwitchKind::Smart;
                }
            }
            return false;
        };
        for (auto const& g : m_physicalTopology.mergedGroups)
        {
            if (pending.contains(g.groupId)) continue;
            if (confirmedSwitched.contains(g.groupId)) continue;
            auto const ownerHost = DisplayConvergence::Detail::ActivePortHostId(g);
            if (!ownerHost.has_value() || *ownerHost == localHostId) continue;
            if (isSmartGroup(g.groupId)) continue;
            // 非 Smart 屏（DDC / PeerDdc / None）：若对端尚未上报 isActive == true，
            // 暂缓电平触发软断开，避免在收到 0x12 DdcRelayRequest 前过早断掉本地 DDC 通道。
            bool peerConfirms = false;
            if (m_peerTopology.has_value())
            {
                for (auto const& ep : g.endpointKeys)
                {
                    auto parsed = PhysicalTopology::ParseEndpointKey(ep);
                    if (!parsed || parsed->first == localHostId) continue;
                    auto const* pd = DisplayConvergence::Detail::FindDisplayByKey(
                        *m_peerTopology, parsed->second);
                    if (pd != nullptr && pd->isActive)
                    {
                        peerConfirms = true;
                        break;
                    }
                }
            }
            if (!peerConfirms)
            {
                pending.insert(g.groupId);
            }
        }
    }
    return pending;
}

bool AppState::IsLocalDesktopSandwiched() const
{
    std::string const localHostId = LocalPeerHostId();
    if (localHostId.empty() || m_displays.size() < 2u)
    {
        return false;
    }
    std::unordered_set<std::string> activeLocalKeys;
    activeLocalKeys.reserve(m_displays.size());
    for (auto const& d : m_displays)
    {
        if (!d.stableKey.empty()) activeLocalKeys.insert(Util::WideToUtf8(d.stableKey));
    }
    auto const axes = DisplayConvergence::DetectCrossHostSandwich(
        activeLocalKeys,
        localHostId,
        m_peerConfig.rememberedDisplayOrigins,
        m_peerConfig.unifiedLayout,
        &m_physicalTopology);
    return axes.xSandwiched || axes.ySandwiched;
}

void AppState::ReconcileLevelTriggeredActiveDisplays(
    char const* reasonTag,
    std::unordered_set<std::string> const& extraDeferredGroupIds)
{
    if (m_inLevelTriggeredReconcile || m_handoff || m_calibrationActive || !m_initialized)
    {
        return;
    }
    if (m_systemSuspended || MonotonicNowMs() <= m_wakeUnplugGraceUntilMs)
    {
        return;
    }
    std::string const localHostId = LocalPeerHostId();
    if (localHostId.empty())
    {
        return;
    }

    struct ScopeReset
    {
        bool& flag;
        ~ScopeReset() { flag = false; }
    };
    std::string const reason = (reasonTag && *reasonTag) ? std::string(reasonTag) : std::string("reconcile");
    {
        m_inLevelTriggeredReconcile = true;
        m_deferredProjectionDuringReconcile = false;
        ScopeReset resetGuard{ m_inLevelTriggeredReconcile };

        auto const pendingGroupIds = CollectPendingHardwareSwitchGroupIds(extraDeferredGroupIds);
        auto const& confirmedSwitched = ConfirmedSwitchedGroupIdsForRevision(m_physicalTopology.revision);
        auto localTopo = BuildLocalPeerTopology();
        auto plan = DisplayConvergence::ComputeLevelTriggeredDesiredDisplays(
            m_physicalTopology,
            localHostId,
            localTopo,
            m_peerTopology,
            m_peerConfig.rememberedDisplayOrigins,
            pendingGroupIds,
            confirmedSwitched);

        // Step A（严格托管阶段 1 & 2，>= 1 块活跃屏即生效）：对齐每块活跃本机屏的 旋转 / 像素分辨率 / 刷新率
        bool const anyRotationFixed = EnforceModeAndRotationCustody(reason.c_str());
        if (anyRotationFixed)
        {
            RefreshPhysicalDisplays();
            localTopo = BuildLocalPeerTopology();
            plan = DisplayConvergence::ComputeLevelTriggeredDesiredDisplays(
                m_physicalTopology,
                localHostId,
                localTopo,
                m_peerTopology,
                m_peerConfig.rememberedDisplayOrigins,
                pendingGroupIds,
                ConfirmedSwitchedGroupIdsForRevision(m_physicalTopology.revision));
        }

        // Step B: 电平触发软断开（HPD 幽灵复活抑制 + 0 屏占位屏在单屏切回后立即清退）
        if (!m_physicalTopology.manualAttributionOnly)
        {
            m_hpdDisconnectBackoff.ObserveTopologyRevision(m_physicalTopology.revision);
            auto const disconnectKeys = DisplayConvergence::ComputePostReconnectDisconnectKeys(
                plan, static_cast<int>(m_displays.size()));
            for (auto const& keyUtf8 : disconnectKeys)
            {
                if (m_displays.size() < 2u) break; // 严格反无头守卫
                int64_t const nowMs = static_cast<int64_t>(MonotonicNowMs());
                if (!m_hpdDisconnectBackoff.ShouldAttempt(keyUtf8, nowMs))
                {
                    MiDisplay::AppLogger::Shared().Debug(
                        "LevelTriggered off-host disconnect throttled by backoff reason=" + reason
                            + " display=" + ShortDisplayKeyUid(Util::Utf8ToWide(keyUtf8))
                            + " failures=" + std::to_string(m_hpdDisconnectBackoff.FailureCount(keyUtf8))
                            + " resurrections=" + std::to_string(m_hpdDisconnectBackoff.ResurrectionCount(keyUtf8)),
                        MiDisplay::LogCategory::Topology);
                    continue;
                }
                auto const res = SetDisplaySoftDisconnectedByKey(
                    Util::Utf8ToWide(keyUtf8),
                    /*disconnect=*/true,
                    /*syncTopologyActivePort=*/false);
                bool const succeeded = (res == SoftDisconnectResult::Ok);
                if (succeeded)
                {
                    m_hpdDisconnectBackoff.RecordSuccess(keyUtf8, static_cast<int64_t>(MonotonicNowMs()));
                }
                else
                {
                    m_hpdDisconnectBackoff.RecordFailure(keyUtf8, static_cast<int64_t>(MonotonicNowMs()));
                }
                MiDisplay::AppLogger::Shared().Info(
                    "LevelTriggered off-host disconnect reason=" + reason
                        + " display=" + ShortDisplayKeyUid(Util::Utf8ToWide(keyUtf8))
                        + " result=" + std::to_string(static_cast<int>(res))
                        + " activeRemaining=" + std::to_string(m_displays.size()),
                    MiDisplay::LogCategory::Topology);
            }
        }
    }
    if (m_deferredProjectionDuringReconcile && m_pendingOsProjectionAfterConvergence)
    {
        m_deferredProjectionDuringReconcile = false;
        ScheduleOrRunConvergedOsProjection((reason + "_post_reconcile").c_str());
    }
}

void AppState::ScheduleOrRunConvergedOsProjection(char const* reasonTag)
{
    uint64_t const nowMs = MonotonicNowMs();
    if (!m_initialized
        || m_systemSuspended
        || m_peerConfig.unifiedLayout.IsEmpty())
    {
        return;
    }
    if (m_inLevelTriggeredReconcile)
    {
        m_pendingOsProjectionAfterConvergence = true;
        m_deferredProjectionDuringReconcile = true;
        return;
    }
    if (m_calibrationActive || m_handoff || nowMs <= m_wakeUnplugGraceUntilMs)
    {
        m_pendingOsProjectionAfterConvergence = true;
        m_osProjectionPendingSinceMs = 0;
        if (!m_calibrationActive && !m_handoff && nowMs <= m_wakeUnplugGraceUntilMs)
        {
            uint64_t const waitMs = (m_wakeUnplugGraceUntilMs - nowMs) + 50ULL;
            uint64_t const gen = ++m_osProjectionTimerGeneration;
            auto weakSelf = weak_from_this();
            auto dispatch = m_dispatch;
            std::string const reason = (reasonTag && *reasonTag) ? std::string(reasonTag) : std::string("converge");
            try
            {
                std::thread([weakSelf, dispatch, gen, waitMs, reason]() {
                    std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
                    if (dispatch)
                    {
                        dispatch([weakSelf, gen, reason]() {
                            auto self = weakSelf.lock();
                            if (!self || self->m_shutdownPrepared) return;
                            if (self->m_osProjectionTimerGeneration != gen) return;
                            if (!self->m_pendingOsProjectionAfterConvergence) return;
                            self->ScheduleOrRunConvergedOsProjection((reason + "_wake_retry").c_str());
                        });
                    }
                }).detach();
            }
            catch (...)
            {
            }
        }
        return;
    }
    std::string const localHostId = LocalPeerHostId();
    if (localHostId.empty())
    {
        return;
    }
    if (m_osProjectionPendingSinceMs == 0)
    {
        m_osProjectionPendingSinceMs = nowMs;
    }
    int64_t const elapsedMs = (nowMs >= m_osProjectionPendingSinceMs)
        ? static_cast<int64_t>(nowMs - m_osProjectionPendingSinceMs)
        : 0;

    auto const localTopo = BuildLocalPeerTopology();
    auto const pendingGroupIds = CollectPendingHardwareSwitchGroupIds();
    auto const levelPlan = DisplayConvergence::ComputeLevelTriggeredDesiredDisplays(
        m_physicalTopology,
        localHostId,
        localTopo,
        m_peerTopology,
        m_peerConfig.rememberedDisplayOrigins,
        pendingGroupIds,
        ConfirmedSwitchedGroupIdsForRevision(m_physicalTopology.revision));
    auto const desiredLocalActiveKeys =
        DisplayConvergence::ComputeDesiredLocalActiveKeys(levelPlan, localTopo);

    std::unordered_set<std::string> observedLocalActiveKeys;
    observedLocalActiveKeys.reserve(m_displays.size());
    for (auto const& d : m_displays)
    {
        if (!d.stableKey.empty())
        {
            observedLocalActiveKeys.insert(Util::WideToUtf8(d.stableKey));
        }
    }

    bool const isSandwiched = IsLocalDesktopSandwiched();
    auto const readiness = DisplayConvergence::EvaluateOsProjectionReadiness(
        desiredLocalActiveKeys,
        observedLocalActiveKeys,
        elapsedMs,
        DisplayConvergence::kOsProjectionMaxWaitMs,
        isSandwiched);

    std::string const reason = (reasonTag && *reasonTag) ? std::string(reasonTag) : std::string("converge");

    if (readiness.action == DisplayConvergence::OsProjectionReadinessAction::DeferPendingMissing)
    {
        m_pendingOsProjectionAfterConvergence = true;
        uint64_t const gen = ++m_osProjectionTimerGeneration;
        auto weakSelf = weak_from_this();
        auto dispatch = m_dispatch;
        MiDisplay::AppLogger::Shared().Debug(
            "Converged OS projection deferred reason=" + reason
                + " missing=" + std::to_string(readiness.missingKeys.size())
                + " elapsedMs=" + std::to_string(elapsedMs),
            MiDisplay::LogCategory::Topology);
        try
        {
            std::thread([weakSelf, dispatch, gen, reason]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                if (dispatch)
                {
                    dispatch([weakSelf, gen, reason]() {
                        auto self = weakSelf.lock();
                        if (!self || self->m_shutdownPrepared) return;
                        if (self->m_osProjectionTimerGeneration != gen) return;
                        if (!self->m_pendingOsProjectionAfterConvergence) return;
                        self->ScheduleOrRunConvergedOsProjection((reason + "_timer").c_str());
                    });
                }
            }).detach();
        }
        catch (...)
        {
        }
        return;
    }

    ++m_osProjectionTimerGeneration;
    m_pendingOsProjectionAfterConvergence = false;
    m_osProjectionPendingSinceMs = 0;

    // Stage 1 & 2: 无论 1 屏还是多屏，先对齐所有活跃屏规范托管的 旋转 / 像素分辨率 / 刷新率（写系统数据库，不改每显示器 DPI）
    bool const anyRotationFixed = EnforceModeAndRotationCustody(reason.c_str());
    if (anyRotationFixed)
    {
        RefreshPhysicalDisplays();
    }

    // Stage 3: 活跃屏 >= 2 时按只读规范常量确定性投影到 Windows OS 原点（夹心时仅会话生效，非夹心写入系统数据库）
    if (m_displays.size() >= 2u)
    {
        auto const freshLocalTopo = BuildLocalPeerTopology();
        auto projectedLayout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            m_peerConfig.unifiedLayout,
            freshLocalTopo,
            m_peerTopology,
            m_peerConfig.unifiedLayout.updatedAtMs,
            /*refreshLocalPositionsFromOs=*/false,
            &m_peerConfig.rememberedDisplayOrigins,
            &m_physicalTopology);
        projectedLayout.updatedByHostId = m_peerConfig.unifiedLayout.updatedByHostId;
        projectedLayout.applyToSystem = false;

        bool const applied = ApplyUnifiedLayoutToLocalSystem(
            projectedLayout,
            /*useCcd=*/true,
            /*saveToDatabase=*/!isSandwiched,
            /*suppressMs=*/2500ULL,
            /*forcePersist=*/false);
        MiDisplay::AppLogger::Shared().Info(
            "Converged OS projection reason=" + reason
                + " timedOut=" + (readiness.timedOut ? "1" : "0")
                + " sandwiched=" + (isSandwiched ? "1" : "0")
                + " applied=" + (applied ? "1" : "0"),
            MiDisplay::LogCategory::Topology);
    }
}

std::unordered_map<std::string, PeerProtocol::DisplayModeCustody> AppState::BuildLocalModeHints(
    bool seedNativeForNewKeys)
{
    std::unordered_map<std::string, PeerProtocol::DisplayModeCustody> hints;
    std::string const localHostId = LocalPeerHostId();
    if (localHostId.empty()) return hints;
    for (auto const& disp : m_displays)
    {
        if (disp.stableKey.empty()) continue;
        std::string const originKey = PeerProtocol::MakeRememberedDisplayOriginKey(
            localHostId, Util::WideToUtf8(disp.stableKey));
        PeerProtocol::DisplayModeCustody mode{};
        mode.pixelWidth = disp.pixelWidth > 0 ? disp.pixelWidth : disp.bounds.Width();
        mode.pixelHeight = disp.pixelHeight > 0 ? disp.pixelHeight : disp.bounds.Height();
        mode.refreshRateHz = disp.refreshRateHz > 0 ? disp.refreshRateHz : 0;
        mode.logicalWidth = disp.bounds.Width() > 0 ? disp.bounds.Width() : 0;
        mode.logicalHeight = disp.bounds.Height() > 0 ? disp.bounds.Height() : 0;
        if (seedNativeForNewKeys
            && !disp.gdiDeviceName.empty()
            && m_peerConfig.rememberedDisplayOrigins.find(originKey) == m_peerConfig.rememberedDisplayOrigins.end())
        {
            // 从未记录过的新端点：以原生 / 最大像素分辨率 + 最高刷新率播种，避免坍缩到低分辨率默认值
            auto const modes = SystemDisplay::EnumerateDisplayModes(disp.gdiDeviceName);
            if (!modes.empty() && !modes.front().rates.empty())
            {
                mode.pixelWidth = static_cast<int>(modes.front().pxW);
                mode.pixelHeight = static_cast<int>(modes.front().pxH);
                mode.refreshRateHz = static_cast<int>(modes.front().rates.front());
                mode.logicalWidth = 0;
                mode.logicalHeight = 0;
            }
        }
        hints[originKey] = mode;
    }
    return hints;
}

bool AppState::EnforceModeAndRotationCustody(char const* reasonTag)
{
    if (m_displays.empty()) return false;
    std::string const localHostId = LocalPeerHostId();
    if (localHostId.empty()) return false;
    std::string const reason = (reasonTag && *reasonTag) ? std::string(reasonTag) : std::string("custody");

    auto const localTopo = BuildLocalPeerTopology();
    auto const mismatches = DisplayConvergence::ComputeCanonicalModeAndRotationMismatches(
        localHostId, localTopo, m_peerConfig.rememberedDisplayOrigins);
    bool anyFixed = false;
    for (auto const& mismatch : mismatches)
    {
        std::wstring const keyW = Util::Utf8ToWide(mismatch.displayKey);
        for (auto const& disp : m_displays)
        {
            if (!OffHostDisconnect::Detail::DisplayKeysEqual(disp.stableKey, keyW)) continue;
            if (disp.gdiDeviceName.empty()) break;
            m_suppressOsLayoutCallbackUntilMs = std::max(
                m_suppressOsLayoutCallbackUntilMs, MonotonicNowMs() + 2500ULL);
            bool const ok = SystemDisplay::ApplyDisplayModeAndRotation(
                disp.gdiDeviceName,
                disp.stableKey,
                mismatch.targetRotationDegrees,
                mismatch.targetPixelWidth,
                mismatch.targetPixelHeight,
                mismatch.targetRefreshRateHz,
                /*saveToDatabase=*/true);
            MiDisplay::AppLogger::Shared().Info(
                "Display custody fix reason=" + reason
                    + " display=" + ShortDisplayKeyUid(disp.stableKey)
                    + " rot=" + std::to_string(PeerProtocol::NormalizeRotationDegrees(disp.rotationDegrees))
                    + "->" + std::to_string(mismatch.targetRotationDegrees)
                    + " px=" + std::to_string(disp.pixelWidth) + "x" + std::to_string(disp.pixelHeight)
                    + "->" + std::to_string(mismatch.targetPixelWidth) + "x" + std::to_string(mismatch.targetPixelHeight)
                    + " hz=" + std::to_string(disp.refreshRateHz) + "->" + std::to_string(mismatch.targetRefreshRateHz)
                    + " ok=" + (ok ? "1" : "0"),
                MiDisplay::LogCategory::Topology);
            if (ok) anyFixed = true;
            break;
        }
    }
    return anyFixed;
}

bool AppState::ApplyInspectorDisplayChange(
    std::wstring const& stableKey,
    std::optional<int> rotationDegrees,
    std::optional<uint32_t> packedModeId,
    std::optional<int> refreshRateHz,
    char const* reasonTag)
{
    if (!m_initialized || stableKey.empty() || m_handoff || m_calibrationActive) return false;

    std::optional<SystemDisplay::DisplayInfo> target;
    for (auto const& d : m_displays)
    {
        if (OffHostDisconnect::Detail::DisplayKeysEqual(d.stableKey, stableKey))
        {
            target = d;
            break;
        }
    }
    if (!target.has_value() || target->gdiDeviceName.empty()) return false;

    int const currentRotation = PeerProtocol::NormalizeRotationDegrees(target->rotationDegrees);
    int const targetRotation = rotationDegrees.has_value()
        ? PeerProtocol::NormalizeRotationDegrees(*rotationDegrees)
        : currentRotation;
    int targetPixelWidth = target->pixelWidth > 0 ? target->pixelWidth : target->bounds.Width();
    int targetPixelHeight = target->pixelHeight > 0 ? target->pixelHeight : target->bounds.Height();
    int targetRefreshRate = target->refreshRateHz;

    if (packedModeId.has_value())
    {
        auto const modes = SystemDisplay::EnumerateDisplayModes(target->gdiDeviceName);
        auto const it = std::find_if(modes.begin(), modes.end(), [&](SystemDisplay::DisplayModeOption const& m) {
            return m.id == *packedModeId;
        });
        if (it == modes.end()) return false;
        // 模式列表已按当前朝向奇偶定向；ApplyDisplayModeAndRotation 会按目标旋转自动转置
        targetPixelWidth = static_cast<int>(it->pxW);
        targetPixelHeight = static_cast<int>(it->pxH);
    }
    if (refreshRateHz.has_value())
    {
        if (*refreshRateHz <= 0) return false;
        targetRefreshRate = *refreshRateHz;
    }

    m_suppressOsLayoutCallbackUntilMs = std::max(
        m_suppressOsLayoutCallbackUntilMs, MonotonicNowMs() + 2500ULL);
    bool const ok = SystemDisplay::ApplyDisplayModeAndRotation(
        target->gdiDeviceName,
        target->stableKey,
        targetRotation,
        targetPixelWidth,
        targetPixelHeight,
        targetRefreshRate,
        /*saveToDatabase=*/true);
    std::string const reason = (reasonTag && *reasonTag) ? std::string(reasonTag) : std::string("inspector");
    MiDisplay::AppLogger::Shared().Info(
        "Inspector display change reason=" + reason
            + " display=" + ShortDisplayKeyUid(target->stableKey)
            + " rot=" + std::to_string(currentRotation) + "->" + std::to_string(targetRotation)
            + " px=" + std::to_string(targetPixelWidth) + "x" + std::to_string(targetPixelHeight)
            + " hz=" + std::to_string(targetRefreshRate)
            + " ok=" + (ok ? "1" : "0"),
        MiDisplay::LogCategory::Topology);
    if (!ok) return false;

    RefreshPhysicalDisplays();
    CommitInspectorDisplayChangeAuthoritatively(target->stableKey, reasonTag);
    return true;
}

void AppState::CommitInspectorDisplayChangeAuthoritatively(std::wstring const& stableKey, char const* reasonTag)
{
    std::string const localHostId = LocalPeerHostId();
    if (localHostId.empty()) return;
    std::string const reason = (reasonTag && *reasonTag) ? std::string(reasonTag) : std::string("inspector");
    std::string const displayKey = Util::WideToUtf8(stableKey);
    std::string const originKey = PeerProtocol::MakeRememberedDisplayOriginKey(localHostId, displayKey);

    // 旋转前的规范中心：旋转 / 改分辨率后本屏物理中心保持不动
    std::optional<PeerProtocol::UnifiedDisplayOriginMm> before;
    if (auto it = m_peerConfig.rememberedDisplayOrigins.find(originKey);
        it != m_peerConfig.rememberedDisplayOrigins.end())
    {
        before = it->second;
    }

    auto const localTopo = BuildLocalPeerTopology();
    int64_t const stampMs = CanonicalNowMs();
    std::optional<PeerProtocol::UnifiedWorkspaceLayout> existingOpt =
        m_peerConfig.unifiedLayout.IsEmpty()
            ? std::nullopt
            : std::optional<PeerProtocol::UnifiedWorkspaceLayout>(m_peerConfig.unifiedLayout);
    auto layout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
        existingOpt,
        localTopo,
        m_peerTopology,
        stampMs,
        /*refreshLocalPositionsFromOs=*/false,
        &m_peerConfig.rememberedDisplayOrigins,
        &m_physicalTopology);
    std::string const normDisplayKey = DisplayConvergence::NormalizeKey(displayKey);
    for (auto& d : layout.displays)
    {
        if (d.hostId != localHostId) continue;
        if (DisplayConvergence::NormalizeKey(d.displayKey) != normDisplayKey) continue;
        // 以刚刷新的真实本机拓扑为准写入新旋转 / 朝向后的物理尺寸
        for (auto const& desc : localTopo.displays)
        {
            if (DisplayConvergence::NormalizeKey(desc.displayKey) != normDisplayKey) continue;
            d.rotationDegrees = PeerProtocol::NormalizeRotationDegrees(desc.rotationDegrees);
            if (desc.orientedWidthMm > 0.0 && desc.orientedHeightMm > 0.0)
            {
                d.widthMm = desc.orientedWidthMm;
                d.heightMm = desc.orientedHeightMm;
            }
            break;
        }
        if (before.has_value()
            && std::isfinite(before->xMm) && std::isfinite(before->yMm)
            && before->widthMm > 0.0 && before->heightMm > 0.0
            && d.widthMm > 0.0 && d.heightMm > 0.0)
        {
            double const cx = before->xMm + before->widthMm * 0.5;
            double const cy = before->yMm + before->heightMm * 0.5;
            d.xMm = std::round((cx - d.widthMm * 0.5) * 10.0) / 10.0;
            d.yMm = std::round((cy - d.heightMm * 0.5) * 10.0) / 10.0;
        }
    }
    layout.v = PeerProtocol::kProtocolVersion;
    layout.updatedAtMs = stampMs;
    layout.updatedByHostId = localHostId;
    layout.applyToSystem = false;
    m_peerConfig.unifiedLayout = std::move(layout);

    auto const modeHints = BuildLocalModeHints(/*seedNativeForNewKeys=*/false);
    PeerProtocol::RecordAuthoritativeDisplayConstants(
        m_peerConfig.rememberedDisplayOrigins,
        m_peerConfig.unifiedLayout,
        &m_physicalTopology,
        stampMs,
        &modeHints);
    SeedKnownDisplayRotationsFromCanonicalOrigins();
    Config::SavePeerAuthoritativeLayout(
        m_peerConfig.unifiedLayout,
        &m_peerConfig.rememberedDisplayOrigins,
        &m_physicalTopology);
    SendPeerTopologyIfConnected();
    SendPeerLayoutIfConnected(false);

    // 多屏：旋转 / 分辨率变化会让 Windows 重排桌面，按规范常量重新投影 OS 原点
    if (m_displays.size() >= 2u)
    {
        m_suppressOsLayoutCallbackUntilMs = std::max(
            m_suppressOsLayoutCallbackUntilMs, MonotonicNowMs() + 2500ULL);
        auto const freshLocalTopo = BuildLocalPeerTopology();
        auto projectedLayout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            m_peerConfig.unifiedLayout,
            freshLocalTopo,
            m_peerTopology,
            m_peerConfig.unifiedLayout.updatedAtMs,
            /*refreshLocalPositionsFromOs=*/false,
            &m_peerConfig.rememberedDisplayOrigins,
            &m_physicalTopology);
        projectedLayout.updatedByHostId = m_peerConfig.unifiedLayout.updatedByHostId;
        projectedLayout.applyToSystem = false;
        bool const applied = ApplyUnifiedLayoutToLocalSystem(
            projectedLayout,
            /*useCcd=*/true,
            /*saveToDatabase=*/!IsLocalDesktopSandwiched(),
            /*suppressMs=*/2500ULL,
            /*forcePersist=*/false);
        MiDisplay::AppLogger::Shared().Info(
            "Inspector display change re-projected OS origins reason=" + reason
                + " applied=" + (applied ? "1" : "0"),
            MiDisplay::LogCategory::Topology);
    }
    RefreshPhysicalDisplays();
    Notify();
}

bool AppState::ApplyInspectorDisplayRotation(std::wstring const& stableKey, int degrees)
{
    if (degrees != 0 && degrees != 90 && degrees != 180 && degrees != 270) return false;
    return ApplyInspectorDisplayChange(stableKey, degrees, std::nullopt, std::nullopt, "inspector_rotation");
}

bool AppState::ApplyInspectorDisplayMode(std::wstring const& stableKey, uint32_t packedModeId)
{
    if (packedModeId == 0u) return false;
    return ApplyInspectorDisplayChange(stableKey, std::nullopt, packedModeId, std::nullopt, "inspector_mode");
}

bool AppState::ApplyInspectorDisplayRefreshRate(std::wstring const& stableKey, int hz)
{
    if (hz <= 0) return false;
    return ApplyInspectorDisplayChange(stableKey, std::nullopt, std::nullopt, hz, "inspector_refresh_rate");
}

void AppState::SendPeerLayoutIfConnected(bool applyToSystem)
{
    SyncSoftKvmContext();
    if (!m_peerLink || !m_peerState.controlConnected) return;
    if (m_peerConfig.unifiedLayout.IsEmpty() && m_physicalTopology.IsEmpty()) return;
    PeerProtocol::UnifiedWorkspaceLayout wire = m_peerConfig.unifiedLayout;
    wire.applyToSystem = applyToSystem;
    if (!m_physicalTopology.IsEmpty())
    {
        wire.physicalTopology = m_physicalTopology;
    }
    else
    {
        wire.physicalTopology.reset();
    }
    if (!wire.sharedNamesOnly && !m_peerConfig.rememberedDisplayOrigins.empty())
    {
        wire.canonicalOrigins = m_peerConfig.rememberedDisplayOrigins;
    }
    else
    {
        wire.canonicalOrigins.reset();
    }
    std::string json = PeerProtocol::SerializeUnifiedWorkspaceLayout(wire);
    m_peerLink->SendControlJson(PeerProtocol::PeerMessageType::SharedLayoutSync, json);
}

bool AppState::SanitizeUnifiedLayoutAgainstLocalTopology()
{
    if ((m_displays.empty() && !m_peerTopology.has_value()) || m_peerConfig.unifiedLayout.IsEmpty()) return false;
    auto localTopo = BuildLocalPeerTopology();

    auto const& current = m_peerConfig.unifiedLayout;
    // 保留已有活跃屏坐标，裁掉本机已软断开/切往异机/拔出的陈旧屏（含本机 0 活跃屏场景）；
    // 保留原 updatedAtMs / updatedByHostId，避免覆盖对端更新的布局。
    auto cleaned = PeerLayout::SynthesizeOrMergeUnifiedLayout(
        current, localTopo, m_peerTopology, current.updatedAtMs, false, &m_peerConfig.rememberedDisplayOrigins, &m_physicalTopology);
    cleaned.updatedByHostId = current.updatedByHostId;
    cleaned.applyToSystem = false;
    if (cleaned.displays == current.displays) return false;

    m_peerConfig.unifiedLayout = std::move(cleaned);
    auto const sanitizeModeHints = BuildLocalModeHints(/*seedNativeForNewKeys=*/true);
    PeerProtocol::RecordInitialDisplayConstantsIfMissing(
        m_peerConfig.rememberedDisplayOrigins,
        m_peerConfig.unifiedLayout,
        &m_physicalTopology,
        &sanitizeModeHints);
    Config::SavePeerRuntimeLayout(
        m_peerConfig.unifiedLayout,
        &m_peerConfig.rememberedDisplayOrigins,
        &m_physicalTopology);
    return true;
}

void AppState::SyncLocalOsLayoutChangeToUnified(bool refreshLocalPositionsFromOs, char const* reasonTag)
{
    if (m_handoff)
    {
        m_handoff->layoutDirty = true;
        return;
    }
    auto localTopo = BuildLocalPeerTopology();
    if (localTopo.displays.empty() && !m_peerTopology.has_value()) return;
    auto const beforeDisplays = m_peerConfig.unifiedLayout.displays;
    std::optional<PeerProtocol::UnifiedWorkspaceLayout> existingOpt =
        m_peerConfig.unifiedLayout.IsEmpty()
            ? std::nullopt
            : std::optional<PeerProtocol::UnifiedWorkspaceLayout>(m_peerConfig.unifiedLayout);

    bool const preserveExistingStamp = !refreshLocalPositionsFromOs
        && existingOpt.has_value()
        && existingOpt->updatedAtMs > 0;
    int64_t const nextTs = preserveExistingStamp ? existingOpt->updatedAtMs : CanonicalNowMs();
    std::string const preservedBy = preserveExistingStamp ? existingOpt->updatedByHostId : std::string{};
    m_peerConfig.unifiedLayout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
        existingOpt, localTopo, m_peerTopology, nextTs, refreshLocalPositionsFromOs,
        &m_peerConfig.rememberedDisplayOrigins, &m_physicalTopology);
    if (preserveExistingStamp && !preservedBy.empty())
    {
        m_peerConfig.unifiedLayout.updatedByHostId = preservedBy;
    }
    m_peerConfig.unifiedLayout.applyToSystem = false;
    if (!(m_peerConfig.unifiedLayout.displays == beforeDisplays))
    {
        std::string const reason = (reasonTag && *reasonTag) ? std::string(reasonTag) : std::string("os_change");
        MiDisplay::AppLogger::Shared().Info(
            "UnifiedLayout updated reason=" + reason
                + " refreshFromOs=" + (refreshLocalPositionsFromOs ? "1" : "0")
                + " count=" + std::to_string(beforeDisplays.size()) + "->" + std::to_string(m_peerConfig.unifiedLayout.displays.size())
                + " before=" + FormatLayoutDisplaysBrief(beforeDisplays)
                + " after=" + FormatLayoutDisplaysBrief(m_peerConfig.unifiedLayout.displays),
            MiDisplay::LogCategory::Topology);
    }
    auto const syncModeHints = BuildLocalModeHints(/*seedNativeForNewKeys=*/true);
    PeerProtocol::RecordInitialDisplayConstantsIfMissing(
        m_peerConfig.rememberedDisplayOrigins,
        m_peerConfig.unifiedLayout,
        &m_physicalTopology,
        &syncModeHints);
    Config::SavePeerRuntimeLayout(
        m_peerConfig.unifiedLayout,
        &m_peerConfig.rememberedDisplayOrigins,
        &m_physicalTopology);
    SendPeerTopologyIfConnected();
    SendPeerLayoutIfConnected(false);
}

bool AppState::ApplyUnifiedLayoutToLocalSystem(
    PeerProtocol::UnifiedWorkspaceLayout const& layout,
    bool useCcd,
    bool saveToDatabase,
    uint64_t suppressMs,
    bool forcePersist)
{
    if (m_displays.size() <= 1 || m_peerConfig.localHostId.empty())
    {
        return false;
    }

    std::vector<PeerLayout::OsDisplayTarget> localTargets;
    localTargets.reserve(m_displays.size());
    for (auto const& d : m_displays)
    {
        PeerLayout::OsDisplayTarget t{};
        t.displayKey = Util::WideToUtf8(d.stableKey);
        t.pnpId = Util::WideToUtf8(d.EdidHardwareId());
        t.serialNumber = d.edidSerialNumber;
        t.osW = std::max(1, d.bounds.Width());
        t.osH = std::max(1, d.bounds.Height());
        t.isPrimary = d.isPrimary;
        localTargets.push_back(std::move(t));
    }

    auto projected = PeerLayout::ProjectHostDisplaysToOsOrigins(layout, m_peerConfig.localHostId, localTargets);
    if (projected.size() <= 1)
    {
        return false;
    }

    std::vector<SystemDisplay::DisplayOriginUpdate> updates;
    updates.reserve(projected.size());
    bool anyDiff = false;
    for (auto const& p : projected)
    {
        std::wstring keyW = Util::Utf8ToWide(p.displayKey);
        for (auto const& d : m_displays)
        {
            if (d.stableKey == keyW && !d.gdiDeviceName.empty())
            {
                if (std::abs(d.bounds.left - p.osX) > 1 || std::abs(d.bounds.top - p.osY) > 1)
                {
                    anyDiff = true;
                }
                updates.push_back(SystemDisplay::DisplayOriginUpdate{ d.gdiDeviceName, p.osX, p.osY });
                break;
            }
        }
    }

    if ((!anyDiff && !forcePersist) || updates.size() <= 1)
    {
        return false;
    }

    // 记录 CCD 平移前的光标像素位置与所在屏幕原点，生效后立即刷新 m_displays 并做光标原点差补偿
    POINT preCursor{};
    bool const hasPreCursor = (GetCursorPos(&preCursor) != FALSE);
    std::wstring cursorDispGdiName;
    int preDispOriginX = 0;
    int preDispOriginY = 0;
    if (hasPreCursor)
    {
        for (auto const& d : m_displays)
        {
            if (!d.gdiDeviceName.empty()
                && preCursor.x >= d.bounds.left && preCursor.x < d.bounds.right
                && preCursor.y >= d.bounds.top && preCursor.y < d.bounds.bottom)
            {
                cursorDispGdiName = d.gdiDeviceName;
                preDispOriginX = d.bounds.left;
                preDispOriginY = d.bounds.top;
                break;
            }
        }
        if (cursorDispGdiName.empty())
        {
            for (auto const& d : m_displays)
            {
                if (!d.gdiDeviceName.empty()
                    && preCursor.x >= d.bounds.left && preCursor.x <= d.bounds.right
                    && preCursor.y >= d.bounds.top && preCursor.y <= d.bounds.bottom)
                {
                    cursorDispGdiName = d.gdiDeviceName;
                    preDispOriginX = d.bounds.left;
                    preDispOriginY = d.bounds.top;
                    break;
                }
            }
        }
    }

    m_suppressOsLayoutCallbackUntilMs = MonotonicNowMs() + suppressMs;
    bool applied = useCcd
        ? SystemDisplay::ApplyDisplayOriginsCcd(updates, saveToDatabase)
        : SystemDisplay::ApplyDisplayOrigins(updates, saveToDatabase);
    MiDisplay::AppLogger::Shared().Info(
        std::string("ApplyUnifiedLayoutToLocalSystem(") + (useCcd ? (saveToDatabase ? "ccd+save" : "ccd") : "cds") + "): "
            + (applied ? "ok" : "failed")
            + " (" + std::to_string(updates.size()) + " displays)",
        MiDisplay::LogCategory::Topology);
    if (applied)
    {
        RefreshPhysicalDisplays();
        if (hasPreCursor && !cursorDispGdiName.empty())
        {
            for (auto const& d : m_displays)
            {
                if (d.gdiDeviceName == cursorDispGdiName)
                {
                    int const dx = d.bounds.left - preDispOriginX;
                    int const dy = d.bounds.top - preDispOriginY;
                    if (dx != 0 || dy != 0)
                    {
                        int const maxX = (std::max)(d.bounds.left, d.bounds.right - 1);
                        int const maxY = (std::max)(d.bounds.top, d.bounds.bottom - 1);
                        int const nextX = std::clamp(static_cast<int>(preCursor.x) + dx, d.bounds.left, maxX);
                        int const nextY = std::clamp(static_cast<int>(preCursor.y) + dy, d.bounds.top, maxY);
                        SetCursorPos(nextX, nextY);
                    }
                    break;
                }
            }
        }
    }
    return applied;
}

void AppState::HandlePeerStateChanged(PeerLink::StateSnapshot const& snap)
{
    bool justConnected = (!m_wasPeerControlConnected && snap.controlConnected);
    bool justDisconnected = (m_wasPeerControlConnected && !snap.controlConnected);
    // 对端重启并快速重连导致 Control TCP 会话被原地静默替换时，controlConnected 保持 true 但 controlSessionGeneration 递增：
    // 必须重新派发拓扑与音频 0x40 握手，防止对端长期停留在 peers=0 半开状态。
    bool const controlSessionReplaced = m_wasPeerControlConnected && snap.controlConnected
        && snap.controlSessionGeneration != 0u
        && snap.controlSessionGeneration != m_lastPeerControlSessionGen;
    std::string prevPeerHostName = m_peerState.peerHostName;
    // 已连接期间无缝切网（有线 <-> 无线 / 对端或本机 IP / IPv6 scope_id 变化）需把最新介质补发给对端并同步音频目标
    bool const linkMediumChanged = m_wasPeerControlConnected && snap.controlConnected
        && !controlSessionReplaced
        && (m_peerState.activePeerIp != snap.activePeerIp
            || m_peerState.activePeerScopeId != snap.activePeerScopeId
            || m_peerState.activeLocalIp != snap.activeLocalIp
            || m_peerState.activeLocalTransport != snap.activeLocalTransport
            || m_peerState.activeIsLinkLocal != snap.activeIsLinkLocal);
    m_wasPeerControlConnected = snap.controlConnected;
    m_lastPeerControlSessionGen = snap.controlConnected ? snap.controlSessionGeneration : 0u;
    m_peerControlConnectedAtomic.store(snap.controlConnected, std::memory_order_release);
    m_peerState = snap;
    SelectMouseSpeedPeer(snap.paired ? snap.peerHostId : std::string{});
    if (justConnected || controlSessionReplaced || justDisconnected)
    {
        m_lastClipboardClockRequest = 0;
        m_lastSentMouseTopology.reset();
        if (m_peerTopology)
        {
            // Wait for the new session to explicitly advertise its capabilities.
            m_peerTopology->rawUnscaledMouseDeltaSupported = false;
            m_peerTopology->systemMouseSpeedScale.reset();
        }
        m_displayIdentifySession = 0;
        m_handoffSession = 0;
        m_handoffRequests.clear();
        m_lastHardwarePanels.clear();
        if (m_handoff && m_handoff->plan.toMac) m_handoff->Cancel();
        for (auto const& e : m_monitors)
            if (e->handoffKey) e->handoffKey = ++m_nextHandoffKey;
    }
    if (m_clipSync)
    {
        m_clipSync->SetPeerConnectionState(snap.controlConnected, snap.bulkConnected, snap.peerOs,
                                           snap.controlSessionGeneration, snap.bulkSessionGeneration);
        m_clipSync->SyncClipboardHistoryOwner(snap.peerHostId, Config::ClipboardSyncEnabled());
    }
    if (m_audioEngine && snap.controlConnected)
    {
        m_audioEngine->UpdateMediaClock(snap.peerHostId, AudioMixer::MediaClockOffset(
            LocalAudioHostId(), snap.peerHostId, snap.peerOs,
            snap.clockSynchronized, snap.clockPeerMinusLocalOffsetUs));
    }

    if (justConnected || controlSessionReplaced)
    {
        if (m_softKvm)
        {
            std::string peerHostId = snap.peerHostId;
            std::string peerOs = snap.peerOs;
            std::string peerName = snap.peerHostName;
            if (m_peerConfig.trustedPeer.has_value())
            {
                if (peerHostId.empty()) peerHostId = m_peerConfig.trustedPeer->peerHostId;
                if (peerOs.empty()) peerOs = m_peerConfig.trustedPeer->peerOs;
                if (peerName.empty()) peerName = m_peerConfig.trustedPeer->peerHostName;
            }
            m_softKvm->SetKnownPeerInfo(peerHostId, peerOs, peerName);
        }
        MiDisplay::AppLogger::Shared().Info(
            "PeerLink connected to " + snap.peerHostName + " (" + snap.activePeerIp + ")",
            MiDisplay::LogCategory::Topology);
        UpsertTrustedPeerHistory(
            snap.peerHostId.empty() && m_peerConfig.trustedPeer ? m_peerConfig.trustedPeer->peerHostId : snap.peerHostId,
            snap.peerHostName.empty() && m_peerConfig.trustedPeer ? m_peerConfig.trustedPeer->peerHostName : snap.peerHostName,
            snap.peerOs.empty() && m_peerConfig.trustedPeer ? m_peerConfig.trustedPeer->peerOs : snap.peerOs,
            LanScanner::FormatCompactDisplayAddress(snap.activePeerIp));
        SendPeerTopologyIfConnected();
        // 重连前先以当前真实本机拓扑清洗磁盘/内存里的陈旧布局，绝不把已软断开/拔出的幽灵屏推回对端
        SanitizeUnifiedLayoutAgainstLocalTopology();
        if ((!m_peerConfig.unifiedLayout.IsEmpty() && m_peerConfig.unifiedLayout.updatedAtMs > 0)
            || std::any_of(m_physicalTopology.mergedGroups.begin(), m_physicalTopology.mergedGroups.end(),
                           [](auto const& group) { return group.sharedName.has_value(); }))
        {
            SendPeerLayoutIfConnected(false);
        }
        // 无论首次建连还是切网静默换链（controlSessionReplaced），只要已有音频引擎与有效对端 IP，
        // 必须无条件刷新对端 UDP 端点（避免被 !controlSessionReplaced 门控锁死导致 TX 卡死在旧网卡地址）。
        if (m_audioEngine && !snap.peerHostId.empty() && !snap.activePeerIp.empty())
        {
            m_audioEngine->UpdatePeerEndpoint(snap.peerHostId, FormatPeerUdpTarget(snap));
        }
        // Phase 5 音频混合器握手（0x40 Hello + 0x41 Catalog + 0x42 StateSync）
        SendAudioSessionHandshakeToPeer();
        if (controlSessionReplaced && m_audioEngine)
        {
            SyncAudioMixerRoutingAndHardware();
        }
    }
    else if (linkMediumChanged)
    {
        MiDisplay::AppLogger::Shared().Info(
            "PeerLink medium changed: " + snap.activePeerIp + " <- " + snap.activeLocalIp
                + " (" + TransportTag(snap.activeLocalTransport) + ")",
            MiDisplay::LogCategory::Topology);
        SendPeerTopologyIfConnected();
        if (m_audioEngine && !snap.peerHostId.empty())
        {
            m_audioEngine->UpdatePeerEndpoint(snap.peerHostId, FormatPeerUdpTarget(snap));
            SyncAudioMixerRoutingAndHardware();
        }
    }
    else if (justDisconnected)
    {
        std::string const& disconnectedPeer = !m_peerState.peerHostName.empty()
            ? m_peerState.peerHostName
            : prevPeerHostName;
        MiDisplay::AppLogger::Shared().Info(
            "PeerLink disconnected from "
                + (disconnectedPeer.empty() ? std::string("peer") : disconnectedPeer)
                + (m_peerState.lastError.empty() ? std::string() : (" (" + m_peerState.lastError + ")")),
            MiDisplay::LogCategory::Topology);
        m_peerTopology.reset();
        m_peerLearnedInputByDisplayKey.clear();
        if (m_audioEngine && !m_peerState.peerHostId.empty())
        {
            m_audioEngine->RemovePeerSession(m_peerState.peerHostId);
        }
        m_remoteAudioCatalogs.clear();
        m_remoteAudioSubscriptions.clear();
        m_pendingPeerAudioHello.reset();
        m_peerAudioHelloFingerprints.clear();
        m_peerAudioSecureMediaActive = false;
        m_peerAudioOpusCapable = false;
        m_lastAudioHelloSelfHealMs = 0u;
        m_hasSentAudioSubscription = false;
        m_lastSentWantSystemAudio = false;
        m_lastSentWantActiveMic = false;
        m_lastSentMaxActiveHwLatencyUs = 0u;
        m_lastSentAudioCatalogSig.clear();
        m_remoteActiveMicLevelPermille.store(0u, std::memory_order_relaxed);
        m_lastSentMicLevelPermille = 0u;
        m_lastSentMicLevelMs = 0u;
        m_audioMicHint.clear();
        EnsureAudioMixerDefaults();
        SyncAudioMixerRoutingAndHardware();
        if (m_softKvm)
        {
            m_softKvm->SetKnownPeerInfo("", "");
        }
        if (m_calibrationActive)
        {
            AbortScreenCalibration("abort_safety", /*notifyPeer=*/false);
        }
        if (m_initialized)
        {
            ReconcileAllPortHosts(false);
            // 对端断连后立刻重评估被对端佐证暂缓的离线安全逃生阀，避免孤岛困死屏幕
            ReconcileOffHostDisconnect();
        }
    }
    SyncSoftKvmContext();
    Notify();
}

void AppState::HandlePeerPairingSucceeded(PeerProtocol::TrustedPeerRecord const& peer)
{
    m_peerConfig.trustedPeer = peer;
    Config::SavePeerLinkConfig(m_peerConfig);
    UpsertTrustedPeerHistory(peer.peerHostId, peer.peerHostName, peer.peerOs,
        LanScanner::FormatCompactDisplayAddress(m_peerState.activePeerIp));
    m_peerRelayStatus.clear();
    if (m_softKvm)
    {
        m_softKvm->SetKnownPeerInfo(peer.peerHostId, peer.peerOs, peer.peerHostName);
    }
    MiDisplay::AppLogger::Shared().Info(
        "PeerLink trusted " + peer.peerHostName + " (" + peer.peerOs + ")",
        MiDisplay::LogCategory::Topology);
    Notify();
}

void AppState::HandlePeerPairingFailed(std::string const& error)
{
    MiDisplay::AppLogger::Shared().Warn(
        "PeerLink connect failed: " + error,
        MiDisplay::LogCategory::Topology);
    Notify();
}

void AppState::HandlePeerRemoteUnpaired()
{
    if (m_calibrationActive)
    {
        AbortScreenCalibration("abort_safety", /*notifyPeer=*/false);
    }
    m_peerConfig.trustedPeer.reset();
    m_peerTopology.reset();
    m_lastMergedTopologyGroupId.reset();
    m_pendingDdcRelays.clear();
    m_pendingLocalDdcSwitches.clear();
    m_inflightIncomingDdcRelayGroupIdsByReqId.clear();
    m_incomingDdcHardGuardDeadlines.clear();
    m_confirmedSwitchedGroupIds.clear();
    m_confirmedSwitchedTopologyRevision = 0;
    m_activeRemoteBrightnessForwardDir = 0;
    m_activePeerSmartRelayTarget.reset();
    m_peerLearnedInputByDisplayKey.clear();
    m_peerRelayStatus.clear();
    if (m_softKvm)
    {
        m_softKvm->SetKnownPeerInfo("", "");
    }
    {
        std::optional<PeerProtocol::UnifiedWorkspaceLayout> existingLayout =
            m_peerConfig.unifiedLayout.IsEmpty()
                ? std::nullopt
                : std::make_optional(m_peerConfig.unifiedLayout);
        auto stripped = PeerLayout::StripRemotePeerDisplaysOnUnpair(
            existingLayout,
            m_peerConfig.localHostId,
            m_peerConfig.rememberedDisplayOrigins,
            CanonicalNowMs());
        if (stripped.has_value())
        {
            m_peerConfig.unifiedLayout = std::move(*stripped);
        }
        else if (!m_displays.empty())
        {
            auto localTopo = BuildLocalPeerTopology();
            m_peerConfig.unifiedLayout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                std::nullopt, localTopo, std::nullopt, CanonicalNowMs(), false, &m_peerConfig.rememberedDisplayOrigins, &m_physicalTopology);
            PeerProtocol::RecordInitialDisplayConstantsIfMissing(
                m_peerConfig.rememberedDisplayOrigins,
                m_peerConfig.unifiedLayout,
                &m_physicalTopology);
        }
        else
        {
            m_peerConfig.unifiedLayout = PeerProtocol::UnifiedWorkspaceLayout{};
        }
    }
    Config::SavePeerLinkConfig(m_peerConfig);
    if (m_initialized)
    {
        ReconcileAllPortHosts(false);
        ReconcileOffHostDisconnect();
    }
    SyncSoftKvmContext();
    Notify();
}

void AppState::HandlePeerControlMessage(
    PeerProtocol::PeerMessageType msgType,
    uint16_t streamId,
    std::vector<uint8_t> const& payload)
{
    std::string json(reinterpret_cast<char const*>(payload.data()), payload.size());
    switch (msgType)
    {
    case PeerProtocol::PeerMessageType::TopologyHello:
    {
        if (auto topo = PeerProtocol::ParsePeerHostTopology(json))
        {
            if (topo->hostId != m_peerState.peerHostId || !m_peerState.controlConnected)
            {
                topo->rawUnscaledMouseDeltaSupported = false;
                topo->systemMouseSpeedScale.reset();
                topo->crossMouseSpeed.reset();
            }
            m_displayIdentifySession = topo->supportsDisplayIdentify && topo->hostId == m_peerState.peerHostId
                ? m_lastPeerControlSessionGen : 0;
            auto const previousSession = m_handoffSession;
            m_handoffSession = topo->supportsDisplayHandoff && topo->hostId == m_peerState.peerHostId
                && topo->os == "macos" ? m_lastPeerControlSessionGen : 0;
            if (m_handoff && m_handoff->plan.toMac &&
                (!m_handoffSession || (m_handoff->plan.holderSource && !topo->supportsRebuildProxy)))
                m_handoff->Cancel();
            bool const publishCatalog = m_handoffSession && m_handoffSession != previousSession;
            bool const clockExchange = topo->clipboardClockRequest || topo->clipboardClockReply;
            if (m_clipSync && m_peerState.controlConnected && topo->hostId == m_peerState.peerHostId)
            {
                if (topo->hasClipboardClock)
                    m_clipSync->HandleClipboardClockHello(topo->clipboardClock, topo->clipboardClockReply);
                // 请求与回应永不搭载在同一帧。关闭同步时也可以回应，且仅发送本机水位。
                if (topo->clipboardClockRequest && !topo->clipboardClockReply
                    && topo->clipboardClockRequest != m_lastClipboardClockRequest)
                {
                    m_lastClipboardClockRequest = topo->clipboardClockRequest;
                    SendPeerTopologyIfConnected(0, topo->clipboardClockRequest);
                }
            }
            // 握手字段只对本次接收有效。拓扑未变时跳过屏幕、音频与 UI 的重复刷新。
            topo->hasClipboardClock = false;
            topo->clipboardClock = topo->clipboardClockRequest = topo->clipboardClockReply = 0;
            bool const mouseUpdate = topo->crossMouseSpeed.has_value();
            bool mouseChanged = false;
            if (m_peerState.controlConnected && topo->hostId == m_mouseSpeedPeerId && topo->hostId == m_peerState.peerHostId)
            {
                if (topo->crossMouseSpeed && topo->crossMouseSpeed->ShouldReplace(
                    m_crossMouseSpeed, LocalPeerHostId(), m_mouseSpeedPeerId))
                {
                    // Incoming edits are not echoed. Reconnects exchange the
                    // last persisted version; concurrent edits have one winner.
                    m_crossMouseSpeed = *topo->crossMouseSpeed;
                    if (m_softKvm) m_softKvm->SetCrossMouseSpeedScale(m_crossMouseSpeed.percent / 100.0);
                    ScheduleMouseSpeedChange(false);
                    mouseChanged = true;
                }
                if (m_peerTopology && m_peerTopology->hostId == topo->hostId
                    && m_peerTopology->systemMouseSpeedScale != topo->systemMouseSpeedScale)
                {
                    m_peerTopology->systemMouseSpeedScale = topo->systemMouseSpeedScale;
                    mouseChanged = true;
                }
            }
            topo->crossMouseSpeed.reset();
            if ((clockExchange || mouseUpdate || mouseChanged) && m_peerTopology && *m_peerTopology == *topo)
            {
                if (publishCatalog) PublishHardwareInputs(true);
                if (mouseChanged && OnMouseSpeedChanged) OnMouseSpeedChanged();
                break;
            }
            // 对端带内通告的物理网卡端点与连接介质：交给 PeerLink 做有线升轨与快照暴露
            if (m_peerLink)
            {
                m_peerLink->SetPeerAdvertisedEndpoints(topo->hostId, topo->advertisedEndpoints);
                PeerLink::TransportKind peerKind = PeerLink::TransportKind::Unknown;
                if (topo->localTransport == "wired") peerKind = PeerLink::TransportKind::Wired;
                else if (topo->localTransport == "wifi") peerKind = PeerLink::TransportKind::Wifi;
                m_peerLink->SetPeerTransport(peerKind);
            }
            m_peerTopology = std::move(*topo);
            if (publishCatalog) PublishHardwareInputs(true);
            if (m_handoff)
            {
                m_handoff->layoutDirty = true;
                Notify();
                break;
            }
            ReconcilePeerDdcMatches();
            if (m_initialized)
            {
                ReconcileAllPortHosts(false);
                // 对端拓扑更新（新增/释放共享屏）后立即重评估被暂缓的离线逃生阀或可见性状态
                ReconcileOffHostDisconnect();
                // 对端确认异机屏已激活时，立即通过电平触发对账清退残留幽灵屏/纠正旋转
                ReconcileLevelTriggeredActiveDisplays("topology_hello");
                if (m_pendingOsProjectionAfterConvergence)
                {
                    ScheduleOrRunConvergedOsProjection("topology_hello");
                }
            }
            UpdateRuntimeDiagnosticSummary();

            // 按活跃屏幕合并/补全缺失显示（保留已有坐标；若此前无已配置布局则 updatedAtMs 保持 0 避免覆盖对端新布局）
            auto localTopo = BuildLocalPeerTopology();
            std::optional<PeerProtocol::UnifiedWorkspaceLayout> existingOpt =
                m_peerConfig.unifiedLayout.IsEmpty()
                    ? std::nullopt
                    : std::optional<PeerProtocol::UnifiedWorkspaceLayout>(m_peerConfig.unifiedLayout);
            int64_t preservedTs = m_peerConfig.unifiedLayout.updatedAtMs;
            auto merged = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                existingOpt, localTopo, m_peerTopology, preservedTs, false, &m_peerConfig.rememberedDisplayOrigins, &m_physicalTopology);
            if (!(merged.displays == m_peerConfig.unifiedLayout.displays))
            {
                m_peerConfig.unifiedLayout = std::move(merged);
                PeerProtocol::RecordInitialDisplayConstantsIfMissing(
                    m_peerConfig.rememberedDisplayOrigins,
                    m_peerConfig.unifiedLayout,
                    &m_physicalTopology);
                Config::SavePeerRuntimeLayout(
                    m_peerConfig.unifiedLayout,
                    &m_peerConfig.rememberedDisplayOrigins,
                    &m_physicalTopology);
            }
            SyncSoftKvmContext();
            if (m_calibrationActive)
            {
                RefreshCalibrationOverlayAndKvm();
            }
            ReconcilePhysicalTopologyAudio();
            SendAudioCatalogSyncToPeer();
            Notify();
        }
        break;
    }
    case PeerProtocol::PeerMessageType::SharedLayoutSync:
    {
        if (auto remote = PeerProtocol::ParseUnifiedWorkspaceLayout(json))
        {
            // Names have independent clocks per persistent group. Merge even
            // when a reconnect carries an equal or older wiring revision.
            bool const acceptWiring = !remote->sharedNamesOnly && remote->physicalTopology
                && !remote->physicalTopology->IsEmpty()
                && PhysicalTopology::ShouldAcceptPhysicalTopology(*remote->physicalTopology, m_physicalTopology);
            bool namesChanged = false;
            if (remote->physicalTopology && !acceptWiring)
            {
                auto next = m_physicalTopology;
                if (PhysicalTopology::PreserveSharedDisplayNames(*remote->physicalTopology, next))
                    namesChanged = SaveSharedDisplayNames(next);
            }
            if (remote->sharedNamesOnly)
            {
                if (namesChanged) Notify();
                break;
            }
            // 1. 独立执行 PhysicalTopologyConfig 的 LWW 仲裁（不受 UnifiedWorkspaceLayout.updatedAtMs 胜负影响）
            bool physicalTopologyAccepted = false;
            bool shouldEchoNewerLocalPhysicalTopology = false;
            bool shouldReconcileActivePorts = false;
            PeerProtocol::PhysicalTopologyConfig prevPhysicalTopology = m_physicalTopology;
            if (remote->physicalTopology.has_value() && !remote->physicalTopology->IsEmpty())
            {
                if (acceptWiring)
                {
                    PhysicalTopology::PreserveSharedDisplayNames(m_physicalTopology, *remote->physicalTopology);
                    m_physicalTopology = *remote->physicalTopology;
                    m_peerConfig.physicalTopology = m_physicalTopology;
                    if (m_lastMergedTopologyGroupId.has_value())
                    {
                        bool stillPresent = false;
                        for (auto const& g : m_physicalTopology.mergedGroups)
                        {
                            if (g.groupId == *m_lastMergedTopologyGroupId)
                            {
                                stillPresent = true;
                                break;
                            }
                        }
                        if (!stillPresent)
                        {
                            m_lastMergedTopologyGroupId.reset();
                        }
                    }
                    physicalTopologyAccepted = true;
                    if (PhysicalTopology::ShouldReconcileIncomingTopologyRevision(
                            m_physicalTopology.revision,
                            m_lastReconciledTopologyRevision))
                    {
                        m_lastReconciledTopologyRevision = m_physicalTopology.revision;
                        shouldReconcileActivePorts = true;
                    }
                }
                else if (PhysicalTopology::ShouldAcceptPhysicalTopology(m_physicalTopology, *remote->physicalTopology))
                {
                    shouldEchoNewerLocalPhysicalTopology = true;
                }
            }
            else if (!m_physicalTopology.IsEmpty())
            {
                shouldEchoNewerLocalPhysicalTopology = true;
            }

            // 1.5 在任何布局对账前立即 LWW 合并对端随 0x11 附带的权威物理常量（canonicalOrigins），
            // 确保后续 SynthesizeOrMergeUnifiedLayout 与 CCD 重连立即读到最新槽位与旋转角。
            bool canonicalOriginsMerged = false;
            if (!remote->sharedNamesOnly
                && remote->canonicalOrigins.has_value()
                && !remote->canonicalOrigins->empty())
            {
                if (PeerProtocol::MergeCanonicalDisplayOrigins(
                        m_peerConfig.rememberedDisplayOrigins,
                        *remote->canonicalOrigins,
                        &m_physicalTopology))
                {
                    canonicalOriginsMerged = true;
                    SeedKnownDisplayRotationsFromCanonicalOrigins();
                }
                m_peerConfig.unifiedLayout.canonicalOrigins.reset();
            }

            // 2. 执行 UnifiedWorkspaceLayout 坐标 LWW 仲裁与去重
            bool echoedLayout = false;
            bool needNotify = physicalTopologyAccepted || namesChanged || canonicalOriginsMerged;
            std::optional<PeerProtocol::UnifiedWorkspaceLayout> localOpt =
                m_peerConfig.unifiedLayout.IsEmpty()
                    ? std::nullopt
                    : std::optional<PeerProtocol::UnifiedWorkspaceLayout>(m_peerConfig.unifiedLayout);
            if (PeerLayout::IsRemoteUnifiedLayoutNewer(localOpt, *remote))
            {
                bool shouldApplyToSystem = remote->applyToSystem;
                bool const isAuthoritativeRemote = shouldApplyToSystem || m_calibrationActive;
                // 严禁原样全盘覆写：以远端坐标为基础，结合真实本机拓扑与对端拓扑裁掉幽灵屏
                // （含本机 activeDisplayCount == 0 时已切往异机的本机屏、对端已下线的屏），同时保留远端对仍活跃屏的排布。
                auto localTopo = BuildLocalPeerTopology();
                if (!localTopo.displays.empty() || m_peerTopology.has_value())
                {
                    std::optional<PeerProtocol::UnifiedWorkspaceLayout> remoteOpt = *remote;
                    auto pruned = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                        remoteOpt, localTopo, m_peerTopology, remote->updatedAtMs, false,
                        &m_peerConfig.rememberedDisplayOrigins, &m_physicalTopology);
                    pruned.updatedByHostId = remote->updatedByHostId;
                    m_peerConfig.unifiedLayout = std::move(pruned);
                }
                else
                {
                    m_peerConfig.unifiedLayout = *remote;
                    if (!m_physicalTopology.IsEmpty())
                    {
                        m_peerConfig.unifiedLayout.physicalTopology = m_physicalTopology;
                    }
                }
                m_peerConfig.unifiedLayout.applyToSystem = false;
                m_peerConfig.unifiedLayout.canonicalOrigins.reset();
                if (isAuthoritativeRemote)
                {
                    // 仅对对端 0x11 权威携带的屏幕写入物理常量，避免把本地刚合成的瞬态屏（如 0° 旋转毛刺）误写为权威常量
                    PeerProtocol::RecordAuthoritativeDisplayConstants(
                        m_peerConfig.rememberedDisplayOrigins,
                        *remote,
                        &m_physicalTopology,
                        remote->updatedAtMs);
                    PeerProtocol::RecordInitialDisplayConstantsIfMissing(
                        m_peerConfig.rememberedDisplayOrigins,
                        m_peerConfig.unifiedLayout,
                        &m_physicalTopology);
                    SeedKnownDisplayRotationsFromCanonicalOrigins();
                    Config::SavePeerLinkConfig(m_peerConfig);
                }
                else
                {
                    PeerProtocol::RecordInitialDisplayConstantsIfMissing(
                        m_peerConfig.rememberedDisplayOrigins,
                        m_peerConfig.unifiedLayout,
                        &m_physicalTopology);
                    if (physicalTopologyAccepted)
                    {
                        Config::SavePeerLinkConfig(m_peerConfig);
                    }
                    else
                    {
                        Config::SavePeerRuntimeLayout(
                            m_peerConfig.unifiedLayout,
                            &m_peerConfig.rememberedDisplayOrigins,
                            &m_physicalTopology);
                    }
                }
                SyncSoftKvmContext();
                if (m_calibrationActive)
                {
                    // 校准期内收到的 0x11：若涉本机多屏原点变化采用 CCD 零闪烁快路径（4000ms 防回环），并同步刷新浮层与热区
                    if (ApplyUnifiedLayoutToLocalSystem(
                            m_peerConfig.unifiedLayout,
                            /*useCcd=*/true,
                            /*saveToDatabase=*/false,
                            kCalibrationCcdSuppressMs))
                    {
                        m_calibrationHasIntraHostOriginChanges = true;
                    }
                    RefreshCalibrationOverlayAndKvm();
                }
                else if (shouldApplyToSystem)
                {
                    bool const saveDb = !IsLocalDesktopSandwiched();
                    ApplyUnifiedLayoutToLocalSystem(
                        m_peerConfig.unifiedLayout,
                        /*useCcd=*/true,
                        /*saveToDatabase=*/saveDb);
                }
                needNotify = true;
            }
            else
            {
                if (physicalTopologyAccepted)
                {
                    // 即使空间坐标未变更，权威合并组/活跃端口更新也需要立刻重算共享屏去重并持久化（运行期只读）
                    auto localTopo = BuildLocalPeerTopology();
                    if (!localTopo.displays.empty() || m_peerTopology.has_value())
                    {
                        auto remerged = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                            localOpt, localTopo, m_peerTopology, m_peerConfig.unifiedLayout.updatedAtMs, false,
                            &m_peerConfig.rememberedDisplayOrigins, &m_physicalTopology);
                        remerged.updatedByHostId = m_peerConfig.unifiedLayout.updatedByHostId;
                        m_peerConfig.unifiedLayout = std::move(remerged);
                        PeerProtocol::RecordInitialDisplayConstantsIfMissing(
                            m_peerConfig.rememberedDisplayOrigins,
                            m_peerConfig.unifiedLayout,
                            &m_physicalTopology);
                    }
                    else if (!m_physicalTopology.IsEmpty())
                    {
                        m_peerConfig.unifiedLayout.physicalTopology = m_physicalTopology;
                    }
                    Config::SavePeerLinkConfig(m_peerConfig);
                    SyncSoftKvmContext();
                }
                else if (canonicalOriginsMerged)
                {
                    Config::SavePeerRuntimeLayout(
                        m_peerConfig.unifiedLayout,
                        &m_peerConfig.rememberedDisplayOrigins,
                        &m_physicalTopology);
                }
                if (localOpt && localOpt->updatedAtMs > remote->updatedAtMs)
                {
                    // Section 3.2: 本机时间戳严格更新 -> 回推本机最新布局覆盖对端陈旧副本
                    SendPeerLayoutIfConnected(false);
                    echoedLayout = true;
                }
            }

            if (shouldReconcileActivePorts)
            {
                CaptureMonitorAudioTransferOnConfigChange(prevPhysicalTopology, m_physicalTopology);
                ReconcilePhysicalTopologyActivePorts(
                    prevPhysicalTopology,
                    m_physicalTopology,
                    std::nullopt,
                    std::nullopt,
                    /*isLocalInitiated=*/false,
                    /*hardwareAlreadyAttempted=*/false,
                    /*hardwareAlreadySwitched=*/false,
                    /*isManualAttributionOnly=*/m_physicalTopology.manualAttributionOnly);
                SendAudioCatalogSyncToPeer();
                needNotify = true;
            }
            else if (physicalTopologyAccepted)
            {
                CaptureMonitorAudioTransferOnConfigChange(prevPhysicalTopology, m_physicalTopology);
                if (!m_physicalTopology.manualAttributionOnly)
                {
                    ReconcileLevelTriggeredActiveDisplays("shared_layout_sync");
                }
                ReconcilePhysicalTopologyAudio();
                SendAudioCatalogSyncToPeer();
                needNotify = true;
            }
            else if (canonicalOriginsMerged && !m_physicalTopology.manualAttributionOnly)
            {
                ReconcileLevelTriggeredActiveDisplays("canonical_origins_sync");
            }
            if (shouldEchoNewerLocalPhysicalTopology && !echoedLayout)
            {
                SendPeerLayoutIfConnected(false);
            }
            if (needNotify)
            {
                Notify();
            }
        }
        break;
    }
    case PeerProtocol::PeerMessageType::CalibrationStateSync:
    {
        HandleCalibrationStateSyncMessage(json);
        break;
    }
    case PeerProtocol::PeerMessageType::CalibrationCursorSync:
    {
        HandleRemoteCalibrationCursorSync(payload);
        break;
    }
    case PeerProtocol::PeerMessageType::DdcRelayRequest:
    {
        if (auto reqOpt = PeerProtocol::ParseDdcRelayRequest(json))
        {
            HandleIncomingDdcRelayRequest(*reqOpt, /*allowRetry=*/true);
        }
        break;
    }
    case PeerProtocol::PeerMessageType::DdcRelayAck:
    {
        if (auto ack = PeerProtocol::ParseDdcRelayAck(json))
        {
            HandleIncomingDdcRelayAck(*ack);
        }
        break;
    }
    case PeerProtocol::PeerMessageType::DisplayBrightnessStep:
    {
        if (auto step = PeerProtocol::ParseDisplayBrightnessStep(json))
        {
            HandleIncomingDisplayBrightnessStep(*step);
        }
        break;
    }
    case PeerProtocol::PeerMessageType::DisplayBrightnessHud:
    {
        if (auto hud = PeerProtocol::ParseDisplayBrightnessHud(json))
        {
            HandleIncomingDisplayBrightnessHud(*hud);
        }
        break;
    }
    case PeerProtocol::PeerMessageType::ClipboardText:
    case PeerProtocol::PeerMessageType::RemoteFileIndex:
    case PeerProtocol::PeerMessageType::FilePullRequest:
    case PeerProtocol::PeerMessageType::FileTransferControl:
    case PeerProtocol::PeerMessageType::DragSessionSync:
    case PeerProtocol::PeerMessageType::DragDropCommit:
    {
        if (m_clipSync)
        {
            m_clipSync->HandleControlMessage(msgType, streamId, payload);
        }
        break;
    }
    case PeerProtocol::PeerMessageType::AudioSessionHello:
    case PeerProtocol::PeerMessageType::AudioCatalogSync:
    case PeerProtocol::PeerMessageType::AudioMixerStateSync:
    case PeerProtocol::PeerMessageType::AudioTileMutation:
    case PeerProtocol::PeerMessageType::AudioGlobalVolumeStep:
    case PeerProtocol::PeerMessageType::AudioStreamSubscription:
    case PeerProtocol::PeerMessageType::AudioDiagnosticStats:
    {
        HandlePeerAudioControlMessage(msgType, json);
        break;
    }
    default:
        break;
    }
}

void AppState::ReconcilePeerDdcMatches()
{
    m_peerLearnedInputByDisplayKey.clear();
    if (!m_peerTopology.has_value()) return;

    auto localTopo = BuildLocalPeerTopology();
    auto matches = PeerLayout::MatchCrossHostMonitors(localTopo.displays, m_peerTopology->displays);
    for (auto const& m : matches)
    {
        auto const& ld = localTopo.displays[m.localIndex];
        auto const& pd = m_peerTopology->displays[m.peerIndex];
        if (pd.anchoredVcp60 > 0 && DdcProtocol::IsValidInputPortValue(static_cast<uint16_t>(pd.anchoredVcp60)))
        {
            std::wstring keyW = Util::Utf8ToWide(ld.displayKey);
            m_peerLearnedInputByDisplayKey[keyW] = static_cast<uint16_t>(pd.anchoredVcp60);
        }
    }
}

bool AppState::SendDdcRelayToPeer(
    std::string const& pnpId,
    uint32_t serialNumber,
    std::string const& targetDisplayKey,
    uint8_t targetInputCode,
    std::string* outRequestId)
{
    if (!m_peerLink || !m_peerState.controlConnected || targetInputCode == 0)
    {
        return false;
    }
    PeerProtocol::DdcRelayRequest req{};
    req.requestId = "win-req-" + std::to_string(++m_ddcRelayReqSeq);
    req.pnpId = pnpId;
    req.serialNumber = serialNumber;
    req.targetDisplayKey = targetDisplayKey;
    req.vcpCode = DdcProtocol::kVcpInputSource;
    req.targetInputCode = targetInputCode;
    bool const sent = m_peerLink->SendControlJson(
        PeerProtocol::PeerMessageType::DdcRelayRequest,
        PeerProtocol::SerializeDdcRelayRequest(req));
    if (sent && outRequestId)
    {
        *outRequestId = req.requestId;
    }
    return sent;
}

void AppState::HandleIncomingDdcRelayRequest(PeerProtocol::DdcRelayRequest const& req, bool allowRetry)
{
    auto sendAck = [&](bool ok, std::string const& error, std::string const& matchedKey) {
        if (!m_peerLink) return;
        PeerProtocol::DdcRelayAck ack{};
        ack.requestId = req.requestId;
        ack.ok = ok;
        ack.error = error;
        ack.matchedDisplayKey = matchedKey;
        m_peerLink->SendControlJson(
            PeerProtocol::PeerMessageType::DdcRelayAck,
            PeerProtocol::SerializeDdcRelayAck(ack));
    };

    auto scheduleShortRetry = [&]() {
        auto weakSelf = weak_from_this();
        auto dispatch = m_dispatch;
        PeerProtocol::DdcRelayRequest reqCopy = req;
        RefreshPhysicalDisplays();
        try
        {
            std::thread([weakSelf, dispatch, reqCopy = std::move(reqCopy)]() mutable {
                std::this_thread::sleep_for(std::chrono::milliseconds(350));
                if (dispatch)
                {
                    dispatch([weakSelf, reqCopy = std::move(reqCopy)]() mutable {
                        if (auto self = weakSelf.lock())
                        {
                            self->HandleIncomingDdcRelayRequest(reqCopy, /*allowRetry=*/false);
                        }
                    });
                }
            }).detach();
        }
        catch (...)
        {
            sendAck(false, "display_not_found", "");
        }
    };

    auto localTopo = BuildLocalPeerTopology();
    auto matchIdx = PeerLayout::FindMatchingDisplayForDdcRelay(localTopo.displays, req);
    if (!matchIdx || *matchIdx >= m_displays.size())
    {
        if (allowRetry)
        {
            scheduleShortRetry();
            return;
        }
        sendAck(false, "display_not_found", "");
        return;
    }

    auto const& targetDisp = m_displays[*matchIdx];
    std::string const matchedKey = Util::WideToUtf8(targetDisp.stableKey);

    // 严格门控：内置屏或白名单智能显示器绝不走 DDC VCP 0x60 盲写
    if (targetDisp.isBuiltin || targetDisp.isSmartMonitor || targetDisp.IsConfigurableSmartMonitor())
    {
        sendAck(false, "ddc_unsupported", matchedKey);
        return;
    }
    ArmSwitchOsLayoutSuppression(6000ULL);

    std::shared_ptr<MonitorEntry> matchedDdc;
    for (auto const& entry : m_monitors)
    {
        if (!entry || !entry->isSyntheticExternal) continue;
        if (OffHostDisconnect::Detail::DisplayKeysEqual(entry->physicalDisplayKey, targetDisp.stableKey))
        {
            matchedDdc = entry;
            break;
        }
    }

    if (!matchedDdc)
    {
        if (allowRetry)
        {
            scheduleShortRetry();
            return;
        }
        sendAck(false, "ddc_unsupported", matchedKey);
        return;
    }

    if (matchedDdc->ddcProbing && allowRetry)
    {
        scheduleShortRetry();
        return;
    }

    if (matchedDdc->backendKind != SystemDisplay::DisplayBackendKind::Ddc
        || !matchedDdc->ddcInputSupported)
    {
        sendAck(false, "ddc_unsupported", matchedKey);
        return;
    }

    EnsureDdcManager();
    std::string reqId = req.requestId;
    std::string targetGroupId;
    if (std::string const localHostId = LocalPeerHostId(); !localHostId.empty())
    {
        if (auto const* grp = DisplayConvergence::Detail::FindMergedGroupForEndpointCaseInsensitive(
                m_physicalTopology, localHostId, matchedKey))
        {
            targetGroupId = grp->groupId;
        }
    }
    std::string const trackingKey = !reqId.empty()
        ? reqId
        : ("incoming#" + std::to_string(++m_incomingDdcRelaySeq));
    if (!targetGroupId.empty())
    {
        m_inflightIncomingDdcRelayGroupIdsByReqId[trackingKey] = targetGroupId;
    }
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    m_ddcManager->SetInputSourceAsync(
        targetDisp.stableKey,
        targetDisp.gdiDeviceName,
        req.targetInputCode,
        [weakSelf, dispatch, reqId, trackingKey, targetGroupId, matchedKey](bool ok, uint8_t, uint32_t) {
            dispatch([weakSelf, reqId, trackingKey, targetGroupId, matchedKey, ok]() {
                auto self = weakSelf.lock();
                if (!self) return;
                self->m_inflightIncomingDdcRelayGroupIdsByReqId.erase(trackingKey);
                if (!targetGroupId.empty())
                {
                    self->m_incomingDdcHardGuardDeadlines.erase(targetGroupId);
                    if (ok)
                    {
                        self->RecordConfirmedSwitchedGroupId(self->m_physicalTopology.revision, targetGroupId);
                    }
                }
                if (!self->m_peerLink) return;
                PeerProtocol::DdcRelayAck ack{};
                ack.requestId = reqId;
                ack.ok = ok;
                ack.error = ok ? "" : "ddc_write_failed";
                ack.matchedDisplayKey = matchedKey;
                self->m_peerLink->SendControlJson(
                    PeerProtocol::PeerMessageType::DdcRelayAck,
                    PeerProtocol::SerializeDdcRelayAck(ack));

                // 0x12 I2C 写完并回发 0x13(ok: true) 后，再按最新物理拓扑条件安全执行本机 OS 软断开
                if (ok && !self->m_physicalTopology.manualAttributionOnly)
                {
                    auto const resolvedTopo = self->BuildResolvedPhysicalTopology();
                    std::wstring const matchedKeyW = Util::Utf8ToWide(matchedKey);
                    bool shouldSoftDisconnect = false;
                    for (auto const& mon : resolvedTopo.monitors)
                    {
                        if (!mon.merged || mon.activeOnLocal) continue;
                        bool matchedMon = !mon.localDisplayKey.empty()
                            && OffHostDisconnect::Detail::DisplayKeysEqual(
                                Util::Utf8ToWide(mon.localDisplayKey),
                                matchedKeyW);
                        if (!matchedMon)
                        {
                            std::string const localHostId = self->LocalPeerHostId();
                            for (auto const& ep : mon.endpointKeys)
                            {
                                if (auto parsed = PhysicalTopology::ParseEndpointKey(ep);
                                    parsed && parsed->first == localHostId
                                    && OffHostDisconnect::Detail::DisplayKeysEqual(
                                        Util::Utf8ToWide(parsed->second),
                                        matchedKeyW))
                                {
                                    matchedMon = true;
                                    break;
                                }
                            }
                        }
                        if (matchedMon)
                        {
                            shouldSoftDisconnect = true;
                            break;
                        }
                    }

                    if (shouldSoftDisconnect)
                    {
                        auto const localTopo = self->BuildLocalPeerTopology();
                        PhysicalTopology::ActivePortOsActions singleDisconnect{};
                        singleDisconnect.disconnectDisplayKeys.push_back(matchedKey);
                        if (self->m_displays.size() >= 2u
                            && !PhysicalTopology::WillOsSoftDisconnectHitAntiHeadless(localTopo, singleDisconnect))
                        {
                            (void)self->SetDisplaySoftDisconnectedByKey(
                                matchedKeyW,
                                /*disconnect=*/true,
                                /*syncTopologyActivePort=*/false);
                            self->ReconcilePhysicalTopologyAudio();
                        }
                        else
                        {
                            MiDisplay::AppLogger::Shared().Info(
                                "DdcRelayRequest 0x12 completed on sole active Windows display; silently skipping 0-path OS soft-disconnect",
                                MiDisplay::LogCategory::Topology);
                        }
                    }
                }
            });
        });
}

void AppState::HandleIncomingDdcRelayAck(PeerProtocol::DdcRelayAck const& ack)
{
    auto it = m_pendingDdcRelays.find(ack.requestId);
    if (it == m_pendingDdcRelays.end())
    {
        m_peerRelayStatus = ack.ok
            ? L"已由协同主机中继切回本机信号源"
            : (L"协同中继失败：" + Util::Utf8ToWide(ack.error));
        Notify();
        return;
    }

    PendingDdcRelayContext ctx = std::move(it->second);
    m_pendingDdcRelays.erase(it);

    // 防过期回调误断屏：若等待期间物理拓扑 revision 已推进，安全丢弃
    if (m_physicalTopology.revision != ctx.revision)
    {
        MiDisplay::AppLogger::Shared().Info(
            "PhysicalTopology discarded stale 0x13 DdcRelayAck reqId=" + ack.requestId
                + " pendingRev=" + std::to_string(ctx.revision)
                + " currentRev=" + std::to_string(m_physicalTopology.revision),
            MiDisplay::LogCategory::Topology);
        return;
    }

    if (ack.ok)
    {
        RecordConfirmedSwitchedGroupId(m_physicalTopology.revision, ctx.groupId);
        m_peerRelayStatus = L"已由协同主机中继切换信号源";
        if (ctx.targetIsLocal && ctx.requestedInputCode > 0u && ctx.requestedInputCode <= 0xFFu)
        {
            for (auto const& lk : ctx.localDisplayKeysForAnchor)
            {
                PersistAnchoredVcp60IfNeeded(Util::Utf8ToWide(lk), ctx.requestedInputCode);
            }
        }
        // 对端 0x13 确认成功后再补执行延迟的本机 OS 软断开（若本机仅剩最后 1 屏则静默跳过）
        for (auto const& dk : ctx.localDisplayKeysToDisconnect)
        {
            if (m_displays.size() < 2u)
            {
                MiDisplay::AppLogger::Shared().Info(
                    "PhysicalTopology 0x13 ACK succeeded on sole active Windows display; silently skipping 0-path OS soft-disconnect",
                    MiDisplay::LogCategory::Topology);
                continue;
            }
            (void)SetDisplaySoftDisconnectedByKey(
                Util::Utf8ToWide(dk),
                /*disconnect=*/true,
                /*syncTopologyActivePort=*/false);
        }
        ReconcilePhysicalTopologyAudio();
        Notify();
    }
    else
    {
        m_peerRelayStatus = L"协同中继失败：" + Util::Utf8ToWide(ack.error);
        RollbackPendingDdcRelay(ctx, ack.error);
    }
}

void AppState::HandlePendingDdcRelayTimeout(std::string const& requestId)
{
    auto it = m_pendingDdcRelays.find(requestId);
    if (it == m_pendingDdcRelays.end()) return;
    PendingDdcRelayContext ctx = std::move(it->second);
    m_pendingDdcRelays.erase(it);
    if (m_physicalTopology.revision != ctx.revision) return;
    RollbackPendingDdcRelay(ctx, "timeout");
}

void AppState::RollbackPendingDdcRelay(PendingDdcRelayContext const& ctx, std::string const& errorCode)
{
    auto rollback = PhysicalTopology::BuildAntiHeadlessRollbackConfig(
        ctx.prevConfig,
        m_physicalTopology,
        LocalPeerHostId(),
        CanonicalNowMs());
    m_lastReconciledTopologyRevision = rollback.revision;
    CommitPhysicalTopology(std::move(rollback), /*broadcastToPeer=*/true);

    std::wstring reason;
    if (errorCode == "ddc_unsupported")
    {
        reason = L"显示器未开启 DDC/CI，请在显示器 OSD 开启后重试";
    }
    else if (errorCode == "display_not_found")
    {
        reason = L"对端未检测到该显示器，无法执行 DDC 切源";
    }
    else if (errorCode == "timeout")
    {
        reason = L"对端 DDC 切源响应超时，已保留当前画面";
    }
    else if (errorCode == "ddc_write_failed")
    {
        reason = L"显示器拒绝 DDC 切源指令，已保留当前画面";
    }
    else
    {
        reason = L"对端 DDC 切源失败（" + Util::Utf8ToWide(errorCode.empty() ? "unknown" : errorCode) + L"）";
    }
    NotifyUser(2u, L"切换信号源失败", reason, 1u);
}

void AppState::HandlePendingLocalDdcSwitchComplete(uint64_t token, bool ok)
{
    auto it = m_pendingLocalDdcSwitches.find(token);
    if (it == m_pendingLocalDdcSwitches.end())
    {
        return;
    }
    PendingLocalDdcSwitch pending = std::move(it->second);
    m_pendingLocalDdcSwitches.erase(it);

    // 若等待 I2C 期间用户又触发了新的切源或拓扑变更，安全丢弃过期回调
    if (m_physicalTopology.revision != pending.revision)
    {
        MiDisplay::AppLogger::Shared().Info(
            "PhysicalTopology discarded stale local DDC switch callback token=" + std::to_string(token)
                + " pendingRev=" + std::to_string(pending.revision)
                + " currentRev=" + std::to_string(m_physicalTopology.revision),
            MiDisplay::LogCategory::Topology);
        return;
    }

    if (ok)
    {
        RecordConfirmedSwitchedGroupId(m_physicalTopology.revision, pending.groupId);
        if (pending.targetIsLocal
            && pending.requestedInputCode > 0u
            && pending.requestedInputCode <= 0xFFu)
        {
            for (auto const& lk : pending.localDisplayKeysForAnchor)
            {
                PersistAnchoredVcp60IfNeeded(Util::Utf8ToWide(lk), pending.requestedInputCode);
            }
        }

        for (auto const& dk : pending.localDisplayKeysToDisconnect)
        {
            auto const localTopo = BuildLocalPeerTopology();
            PhysicalTopology::ActivePortOsActions singleDisconnect{};
            singleDisconnect.disconnectDisplayKeys.push_back(dk);
            if (m_displays.size() < 2u
                || PhysicalTopology::WillOsSoftDisconnectHitAntiHeadless(localTopo, singleDisconnect))
            {
                MiDisplay::AppLogger::Shared().Info(
                    "PhysicalTopology local DDC switch succeeded on sole active Windows display; silently skipping 0-path OS soft-disconnect",
                    MiDisplay::LogCategory::Topology);
                continue;
            }
            (void)SetDisplaySoftDisconnectedByKey(
                Util::Utf8ToWide(dk),
                /*disconnect=*/true,
                /*syncTopologyActivePort=*/false);
        }
        ReconcilePhysicalTopologyAudio();
        Notify();
    }
    else
    {
        auto rollback = PhysicalTopology::BuildAntiHeadlessRollbackConfig(
            pending.prevConfig,
            m_physicalTopology,
            LocalPeerHostId(),
            CanonicalNowMs());
        m_lastReconciledTopologyRevision = rollback.revision;
        CommitPhysicalTopology(std::move(rollback), /*broadcastToPeer=*/true);

        std::wstring const reason = pending.displayLabel.empty()
            ? L"显示器未响应 DDC/CI 切源指令，已保留当前画面"
            : (pending.displayLabel + L" 未响应 DDC/CI 切源指令，已保留当前画面");
        NotifyUser(2u, L"切换信号源失败", reason, 1u);
    }
}

std::optional<AppState::RelayPullBackCandidate> AppState::FindRelayPullBackCandidate(int monitorIndex) const
{
    if (!m_peerState.controlConnected || !m_peerTopology.has_value())
    {
        return std::nullopt;
    }

    auto localTopo = BuildLocalPeerTopology();
    auto matches = PeerLayout::MatchCrossHostMonitors(localTopo.displays, m_peerTopology->displays);

    // 优先查找：在 Peer 上活跃、但在本地已切走（离线）且记住本机锚定端口的共享 DDC 显示器；
    // 若用户显式指定 monitorIndex，也允许直接触发中继。
    std::optional<RelayPullBackCandidate> fallbackActive;
    for (auto const& m : matches)
    {
        auto const& ld = localTopo.displays[m.localIndex];
        auto const& pd = m_peerTopology->displays[m.peerIndex];
        if (!pd.isActive
            || ld.isSmartMonitor
            || pd.isSmartMonitor
            || !pd.supportsDdcInput
            || ld.anchoredVcp60 <= 0
            || ld.anchoredVcp60 >= 255) continue;

        RelayPullBackCandidate cand{};
        cand.monitorName = Util::Utf8ToWide(pd.name.empty() ? ld.name : pd.name);
        cand.pnpId = ld.pnpId.empty() ? pd.pnpId : ld.pnpId;
        cand.serialNumber = ld.serialNumber != 0 ? ld.serialNumber : pd.serialNumber;
        cand.peerDisplayKey = pd.displayKey;
        cand.localAnchoredCode = static_cast<uint8_t>(ld.anchoredVcp60);

        if (monitorIndex >= 0 && monitorIndex < static_cast<int>(m_monitors.size()))
        {
            if (Util::WideToUtf8(m_monitors[static_cast<size_t>(monitorIndex)]->physicalDisplayKey) == ld.displayKey)
            {
                return cand;
            }
        }
        if (!ld.isActive)
        {
            return cand;
        }
        if (!fallbackActive.has_value())
        {
            fallbackActive = std::move(cand);
        }
    }
    return fallbackActive;
}

void AppState::ScanPeersNow()
{
    if (m_peerLink)
    {
        m_peerLink->ScanNow();
    }
}

void AppState::ConnectPeerByDiscoveredIndex(int discoveredIndex)
{
    if (!m_peerLink) return;
    if (discoveredIndex >= 0 && discoveredIndex < static_cast<int>(m_peerState.discoveredHosts.size()))
    {
        auto const& host = m_peerState.discoveredHosts[static_cast<size_t>(discoveredIndex)];
        m_peerLink->ConnectToHost(host.hostId);
    }
}

void AppState::ConnectPeerByIp(std::string const& ip)
{
    if (!m_peerLink || ip.empty()) return;
    m_peerLink->ConnectToIp(ip);
}

void AppState::RespondPendingPeerTrust(bool allow)
{
    if (m_peerLink)
    {
        m_peerLink->ApprovePendingTrust(allow);
    }
}

void AppState::UnpairPeer()
{
    if (m_calibrationActive)
    {
        AbortScreenCalibration("abort_safety", /*notifyPeer=*/false);
    }
    if (m_peerLink)
    {
        m_peerLink->Unpair();
    }
    m_peerConfig.trustedPeer.reset();
    m_peerTopology.reset();
    m_lastMergedTopologyGroupId.reset();
    m_pendingDdcRelays.clear();
    m_pendingLocalDdcSwitches.clear();
    m_inflightIncomingDdcRelayGroupIdsByReqId.clear();
    m_incomingDdcHardGuardDeadlines.clear();
    m_confirmedSwitchedGroupIds.clear();
    m_confirmedSwitchedTopologyRevision = 0;
    m_activeRemoteBrightnessForwardDir = 0;
    m_activePeerSmartRelayTarget.reset();
    m_peerLearnedInputByDisplayKey.clear();
    m_peerRelayStatus.clear();
    if (m_softKvm)
    {
        m_softKvm->SetKnownPeerInfo("", "");
    }
    // 解除配对后剥离对端屏与远端记忆键，100% 保留本机多屏已校准物理毫米坐标
    {
        std::optional<PeerProtocol::UnifiedWorkspaceLayout> existingLayout =
            m_peerConfig.unifiedLayout.IsEmpty()
                ? std::nullopt
                : std::make_optional(m_peerConfig.unifiedLayout);
        auto stripped = PeerLayout::StripRemotePeerDisplaysOnUnpair(
            existingLayout,
            m_peerConfig.localHostId,
            m_peerConfig.rememberedDisplayOrigins,
            CanonicalNowMs());
        if (stripped.has_value())
        {
            m_peerConfig.unifiedLayout = std::move(*stripped);
        }
        else if (!m_displays.empty())
        {
            auto localTopo = BuildLocalPeerTopology();
            m_peerConfig.unifiedLayout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                std::nullopt, localTopo, std::nullopt, CanonicalNowMs(), false, &m_peerConfig.rememberedDisplayOrigins, &m_physicalTopology);
            PeerProtocol::RecordInitialDisplayConstantsIfMissing(
                m_peerConfig.rememberedDisplayOrigins,
                m_peerConfig.unifiedLayout,
                &m_physicalTopology);
        }
        else
        {
            m_peerConfig.unifiedLayout = PeerProtocol::UnifiedWorkspaceLayout{};
        }
    }
    Config::SavePeerLinkConfig(m_peerConfig);
    SyncSoftKvmContext();
    Notify();
}

void AppState::ApplyCanvasUnifiedLayout(
    std::vector<PeerProtocol::UnifiedDisplayPlacement> const& editedDisplays,
    bool applyToSystem)
{
    if (editedDisplays.empty()) return;
    PeerProtocol::UnifiedWorkspaceLayout next{};
    next.v = PeerProtocol::kProtocolVersion;
    next.updatedAtMs = CanonicalNowMs();
    next.updatedByHostId = m_peerConfig.localHostId;
    next.applyToSystem = false;
    next.displays = editedDisplays;
    if (!m_physicalTopology.IsEmpty())
    {
        next.physicalTopology = m_physicalTopology;
    }
    // TrayProtocol::UnifiedDisplayItem 不含 smartMonitorId 等扩展字段，覆盖前按 (hostId, displayKey) 回填保留
    PeerLayout::BackfillDisplayMetadataFromExisting(next.displays, m_peerConfig.unifiedLayout);

    PeerProtocol::UnifiedWorkspaceLayout const prevLayout = m_peerConfig.unifiedLayout;
    m_peerConfig.unifiedLayout = std::move(next);
    PeerProtocol::RecordAuthoritativeDisplayConstants(
        m_peerConfig.rememberedDisplayOrigins,
        m_peerConfig.unifiedLayout,
        &m_physicalTopology,
        m_peerConfig.unifiedLayout.updatedAtMs);
    SeedKnownDisplayRotationsFromCanonicalOrigins();
    Config::SavePeerAuthoritativeLayout(
        m_peerConfig.unifiedLayout,
        &m_peerConfig.rememberedDisplayOrigins,
        &m_physicalTopology);
    if (m_calibrationActive)
    {
        TouchCalibrationActivity();
        bool const peerIntraChanged = DidPeerIntraHostOriginsChange(prevLayout, m_peerConfig.unifiedLayout);
        SendPeerLayoutIfConnected(peerIntraChanged);
        if (ApplyUnifiedLayoutToLocalSystem(
                m_peerConfig.unifiedLayout,
                /*useCcd=*/true,
                /*saveToDatabase=*/false,
                kCalibrationCcdSuppressMs))
        {
            m_calibrationHasIntraHostOriginChanges = true;
        }
        SyncSoftKvmContext();
        RefreshCalibrationOverlayAndKvm();
    }
    else
    {
        SendPeerLayoutIfConnected(applyToSystem);
        if (applyToSystem)
        {
            bool const saveDb = !IsLocalDesktopSandwiched();
            ApplyUnifiedLayoutToLocalSystem(
                m_peerConfig.unifiedLayout,
                /*useCcd=*/true,
                /*saveToDatabase=*/saveDb);
        }
        SyncSoftKvmContext();
    }
    Notify();
}

void AppState::ReloadAndSyncPeerLayout()
{
    auto fresh = Config::LoadPeerLinkConfig();
    if (!fresh.rememberedDisplayOrigins.empty())
    {
        if (PeerProtocol::MergeCanonicalDisplayOrigins(
                m_peerConfig.rememberedDisplayOrigins,
                fresh.rememberedDisplayOrigins,
                &m_physicalTopology))
        {
            SeedKnownDisplayRotationsFromCanonicalOrigins();
        }
    }
    std::optional<PeerProtocol::UnifiedWorkspaceLayout> curOpt =
        m_peerConfig.unifiedLayout.IsEmpty()
            ? std::nullopt
            : std::optional<PeerProtocol::UnifiedWorkspaceLayout>(m_peerConfig.unifiedLayout);
    if (!fresh.unifiedLayout.IsEmpty()
        && PeerLayout::IsRemoteUnifiedLayoutNewer(curOpt, fresh.unifiedLayout))
    {
        m_peerConfig.unifiedLayout = fresh.unifiedLayout;
        PeerProtocol::RecordInitialDisplayConstantsIfMissing(
            m_peerConfig.rememberedDisplayOrigins,
            m_peerConfig.unifiedLayout,
            &m_physicalTopology);
    }
    SendPeerLayoutIfConnected(false);
    Notify();
}

void AppState::RelayDdcBackToLocal(int monitorIndex)
{
    auto cand = FindRelayPullBackCandidate(monitorIndex);
    if (!cand)
    {
        m_peerRelayStatus = L"未找到可中继切回的共享显示器";
        Notify();
        return;
    }
    bool sent = SendDdcRelayToPeer(
        cand->pnpId,
        cand->serialNumber,
        cand->peerDisplayKey,
        cand->localAnchoredCode);
    m_peerRelayStatus = sent
        ? (L"正在请求 " + Util::Utf8ToWide(m_peerState.peerHostName) + L" 切回本机...")
        : L"协同通道未连接，无法发送中继请求";
    Notify();
}

void AppState::StartClipboardAndFileSync(HWND listenerHwnd)
{
    if (!m_clipSync)
    {
        m_clipSync = std::make_unique<ClipboardAndFileSync::Manager>();
    }
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;

    ClipboardAndFileSync::Callbacks cbs{};
    cbs.dispatchToTray = [weakSelf, dispatch](std::function<void()> fn) {
        if (dispatch) dispatch([weakSelf, fn = std::move(fn)]() {
            if (auto self = weakSelf.lock(); self && !self->m_shutdownPrepared) fn();
        });
    };
    cbs.isCurrentSession = [weakSelf](bool bulk, uint64_t generation) {
        auto self = weakSelf.lock();
        return self && self->m_peerLink && self->m_peerLink->IsCurrentSession(bulk, generation);
    };
    cbs.requestClipboardClock = [weakSelf](uint64_t requestId) {
        if (auto self = weakSelf.lock()) self->SendPeerTopologyIfConnected(requestId, 0);
    };
    cbs.sendControlJson = [weakSelf](PeerProtocol::PeerMessageType type, std::string_view json, uint16_t streamId) -> bool {
        if (auto self = weakSelf.lock())
        {
            return self->m_peerLink && self->m_peerLink->SendControlJson(type, json, streamId);
        }
        return false;
    };
    cbs.sendBulkMessage = [weakSelf](PeerProtocol::PeerMessageType type, uint8_t const* data, size_t len, uint16_t streamId) -> bool {
        if (auto self = weakSelf.lock())
        {
            return self->m_peerLink && self->m_peerLink->SendBulkMessage(type, data, len, streamId);
        }
        return false;
    };
    cbs.sendBulkFrame = [weakSelf](PeerProtocol::PeerMessageType type, uint8_t const* data, size_t len, uint16_t streamId, ClipboardSync::BulkPriority priority) -> bool {
        if (auto self = weakSelf.lock())
        {
            return self->m_peerLink && self->m_peerLink->EnqueueBulkFrame(type, data, len, streamId, priority);
        }
        return false;
    };
    cbs.purgeBulkStream = [weakSelf](uint16_t streamId, bool rejectFuture) -> std::vector<ClipboardSync::BulkFrame> {
        if (auto self = weakSelf.lock())
        {
            if (self->m_peerLink)
            {
                return self->m_peerLink->PurgeBulkStream(streamId, rejectFuture);
            }
        }
        return {};
    };
    cbs.unblockBulkStream = [weakSelf](uint16_t streamId) {
        if (auto self = weakSelf.lock())
        {
            if (self->m_peerLink)
            {
                self->m_peerLink->UnblockBulkStream(streamId);
            }
        }
    };
    cbs.removeBulkStream = [weakSelf](uint16_t streamId) {
        if (auto self = weakSelf.lock())
        {
            if (self->m_peerLink)
            {
                self->m_peerLink->RemoveBulkStream(streamId);
            }
        }
    };
    cbs.shouldUseSmallBulkChunks = [weakSelf]() -> bool {
        if (auto self = weakSelf.lock())
        {
            return self->m_peerLink && self->m_peerLink->ShouldUseSmallBulkChunks();
        }
        return false;
    };
    cbs.onStateChanged = [weakSelf]() {
        if (auto self = weakSelf.lock())
        {
            self->Notify();
        }
    };
    cbs.onTransferTimerNeeded = [weakSelf](bool active) {
        if (auto self = weakSelf.lock())
        {
            if (self->OnTransferTimerNeeded)
            {
                self->OnTransferTimerNeeded(active);
            }
        }
    };
    cbs.onRemoteDragVisualChanged = [weakSelf](bool active, ClipboardSync::DragFileIconKind iconKind, int itemCount) {
        if (auto self = weakSelf.lock())
        {
            if (self->m_softKvm)
            {
                self->m_softKvm->SetRemoteDragVisual(active, iconKind, itemCount);
            }
        }
    };
    cbs.onHistoryChanged = [weakSelf]() {
        if (auto self = weakSelf.lock())
        {
            if (self->m_onClipboardHistoryChanged)
            {
                self->m_onClipboardHistoryChanged();
            }
            else
            {
                self->Notify();
            }
        }
    };

    m_clipSync->Start(
        listenerHwnd,
        m_peerConfig.localHostId,
        Config::ClipboardSyncEnabled(),
        Config::DefaultPasteDirectory(),
        std::move(cbs));
    m_clipSync->SetPeerConnectionState(m_peerState.controlConnected, m_peerState.bulkConnected, m_peerState.peerOs,
                                       m_peerState.controlSessionGeneration, m_peerState.bulkSessionGeneration);
    m_clipSync->SyncClipboardHistoryOwner(m_peerState.peerHostId, Config::ClipboardSyncEnabled());
    Notify();
}

void AppState::HandleClipboardUpdate()
{
    if (m_clipSync) m_clipSync->HandleClipboardUpdate();
}

bool AppState::HandleClipboardHotkey(int hotkeyId)
{
    return m_clipSync && m_clipSync->HandleHotkey(hotkeyId);
}

void AppState::TickClipboardTransfer()
{
    if (m_clipSync) m_clipSync->Tick();
}

void AppState::SetClipboardSyncEnabled(bool enabled)
{
    Config::SetClipboardSyncEnabled(enabled);
    if (m_clipSync)
    {
        m_clipSync->SetEnabled(enabled);
        m_clipSync->SyncClipboardHistoryOwner(m_peerState.peerHostId, enabled);
    }
    else
    {
        Notify();
    }
}

void AppState::ReloadClipboardSyncPrefs()
{
    if (m_clipSync)
    {
        bool const enabled = Config::ClipboardSyncEnabled();
        m_clipSync->SetEnabled(enabled);
        m_clipSync->SetDefaultPasteDirectory(Config::DefaultPasteDirectory());
        m_clipSync->SyncClipboardHistoryOwner(m_peerState.peerHostId, enabled);
    }
    Notify();
}

std::vector<ClipboardAndFileSync::ClipboardHistorySummary> AppState::GetClipboardHistorySummaries() const
{
    return m_clipSync
        ? m_clipSync->GetClipboardHistorySummaries()
        : std::vector<ClipboardAndFileSync::ClipboardHistorySummary>{};
}

std::vector<ClipboardSync::TransferSnapshot> AppState::GetTransferSnapshots() const
{
    return m_clipSync
        ? m_clipSync->GetTransferSnapshots()
        : std::vector<ClipboardSync::TransferSnapshot>{};
}

bool AppState::CopyClipboardHistoryEntry(uint32_t entryId)
{
    return m_clipSync && m_clipSync->CopyClipboardHistoryEntry(entryId);
}

void AppState::ClearClipboardHistory()
{
    if (m_clipSync)
    {
        m_clipSync->ClearClipboardHistory();
    }
}

void AppState::SetClipboardHistoryChangedCallback(std::function<void()> cb)
{
    m_onClipboardHistoryChanged = std::move(cb);
}

void AppState::PasteRemoteFilesToDefault()
{
    if (m_clipSync) m_clipSync->TriggerPasteToDefaultFolder();
}

void AppState::PasteRemoteFilesToDirectory(std::wstring const& destDir)
{
    if (m_clipSync)
    {
        if (destDir.empty()) m_clipSync->TriggerPasteToDefaultFolder();
        else m_clipSync->TriggerPasteToDirectory(destDir);
    }
}

void AppState::DismissRemoteFileIndex()
{
    if (m_clipSync) m_clipSync->DismissPendingRemoteIndex();
}

void AppState::PauseFileTransfer(uint32_t slotId)
{
    if (!m_clipSync) return;
    if (slotId != 0)
    {
        (void)m_clipSync->PauseTransferBySlot(slotId);
    }
    else
    {
        auto snaps = m_clipSync->GetTransferSnapshots();
        for (auto const& s : snaps)
        {
            if (s.phase == ClipboardSync::TransferPhase::Running && s.slotId != 0)
            {
                (void)m_clipSync->PauseTransferBySlot(s.slotId);
                break;
            }
        }
    }
    Notify();
}

void AppState::ResumeFileTransfer(uint32_t slotId)
{
    if (!m_clipSync) return;
    if (slotId != 0)
    {
        (void)m_clipSync->ResumeTransferBySlot(slotId);
    }
    else
    {
        auto snaps = m_clipSync->GetTransferSnapshots();
        for (auto const& s : snaps)
        {
            if (s.phase == ClipboardSync::TransferPhase::Paused && s.slotId != 0)
            {
                (void)m_clipSync->ResumeTransferBySlot(s.slotId);
                break;
            }
        }
    }
    Notify();
}

void AppState::CancelFileTransfer(uint32_t slotId)
{
    if (!m_clipSync) return;
    if (slotId != 0)
    {
        (void)m_clipSync->CancelTransferBySlot(slotId);
    }
    else
    {
        m_clipSync->CancelActiveTransfer();
    }
    Notify();
}

void AppState::DismissTransferCapsule(uint32_t slotId)
{
    if (!m_clipSync) return;
    if (slotId != 0)
    {
        m_clipSync->DismissTransferBySlot(slotId);
    }
    else
    {
        m_clipSync->DismissTransferCapsule();
    }
    Notify();
}

void AppState::HandleSystemSuspend()
{
    m_systemSuspended = true;
    m_suppressOsLayoutPushUntilMs = std::max(
        m_suppressOsLayoutPushUntilMs,
        MonotonicNowMs() + PeerProtocol::kSuspendTopologyFreezeMs);
    if (OnScheduleOffHostTimer)
    {
        OnScheduleOffHostTimer(std::nullopt);
    }
    if (m_calibrationActive)
    {
        AbortScreenCalibration("abort_safety", /*notifyPeer=*/true);
    }
    if (m_softKvm)
    {
        m_softKvm->HandleSystemSuspendOrLock();
    }
    UpdateRuntimeDiagnosticSummary();
}

void AppState::StartSoftKvm()
{
    m_softKvmConfig = Config::LoadSoftKvmConfig();
    m_processElevated = SoftKvm::IsCurrentProcessElevated();
    {
        auto weakSelf = weak_from_this();
        auto dispatch = m_dispatch;
        try
        {
            std::thread([weakSelf, dispatch] {
                bool const installed = SoftKvm::IsElevatedStartupTaskInstalled();
                SoftKvm::InputServiceStatus const svcStatus = SoftKvm::QueryInputServiceStatus();
                bool const fwAllowed = SoftKvm::IsFirewallRulesAllowed();
                dispatch([weakSelf, installed, svcStatus, fwAllowed] {
                    if (auto self = weakSelf.lock())
                    {
                        bool changed = false;
                        if (self->m_elevatedTaskInstalled != installed)
                        {
                            self->m_elevatedTaskInstalled = installed;
                            changed = true;
                        }
                        if (self->m_firewallAllowed != fwAllowed)
                        {
                            self->m_firewallAllowed = fwAllowed;
                            changed = true;
                        }
                        if (!self->m_inputServiceStatus.connected)
                        {
                            self->m_inputServiceStatus = svcStatus;
                            changed = true;
                        }
                        else
                        {
                            self->m_inputServiceStatus.installed = svcStatus.installed;
                            self->m_inputServiceStatus.running = svcStatus.running;
                            if (self->m_inputServiceStatus.updateState == 0)
                            {
                                self->m_inputServiceStatus.updateState = svcStatus.updateState;
                            }
                            changed = true;
                        }
                        if (changed)
                        {
                            self->Notify();
                        }
                    }
                });
            }).detach();
        }
        catch (...)
        {
        }
    }

    if (!m_softKvm)
    {
        m_softKvm = std::make_unique<SoftKvm::Engine>();
    }

    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    SoftKvm::EngineCallbacks cbs{};
    cbs.sendControlBinary = [weakSelf](PeerProtocol::PeerMessageType type, uint8_t const* data, size_t len) -> bool {
        if (auto self = weakSelf.lock())
        {
            return self->m_peerLink && self->m_peerLink->SendControlMessage(type, data, len, 0);
        }
        return false;
    };
    cbs.sendControlJson = [weakSelf](PeerProtocol::PeerMessageType type, std::string_view json) -> bool {
        if (auto self = weakSelf.lock())
        {
            return self->m_peerLink && self->m_peerLink->SendControlJson(type, json, 0);
        }
        return false;
    };
    cbs.onStateChanged = [weakSelf, dispatch](SoftKvm::KvmState) {
        if (dispatch)
        {
            dispatch([weakSelf]() {
                if (auto self = weakSelf.lock())
                {
                    self->Notify();
                }
            });
        }
    };
    cbs.onInputServiceStatusChanged = [weakSelf, dispatch](SoftKvm::InputServiceStatus const& status) {
        if (dispatch)
        {
            dispatch([weakSelf, status]() {
                if (auto self = weakSelf.lock())
                {
                    self->m_inputServiceStatus = status;
                    self->Notify();
                }
            });
        }
    };
    cbs.onMouseSourceChanged = [weakSelf, dispatch] {
        if (dispatch) dispatch([weakSelf] {
            if (auto self = weakSelf.lock(); self && !self->m_shutdownPrepared && self->OnMouseSpeedChanged)
                self->OnMouseSpeedChanged();
        });
    };
    cbs.onCrossingModeChanged = [weakSelf, dispatch](bool /*crossingActive*/, bool /*cursorLockedOnPeer*/) {
        if (dispatch)
        {
            dispatch([weakSelf]() {
                if (auto self = weakSelf.lock())
                {
                    self->Notify();
                }
            });
        }
    };
    // Symmetric KVM v2: 绑定 PeerClockSync 微秒统一时间轴与对端协议能力查询
    cbs.getClockSyncSnapshot = [weakSelf]() {
        if (auto self = weakSelf.lock())
        {
            if (self->m_peerLink)
            {
                return self->m_peerLink->ClockSyncSnapshot();
            }
        }
        return decltype(std::declval<PeerLink::Manager&>().ClockSyncSnapshot()){};
    };
    cbs.canonicalNowMs = [weakSelf]() -> int64_t {
        if (auto self = weakSelf.lock())
        {
            if (self->m_peerLink)
            {
                return self->m_peerLink->CanonicalNowMs();
            }
        }
        return 0;
    };
    cbs.getPeerSupportsSymmetricV2 = [weakSelf]() -> bool {
        if (auto self = weakSelf.lock())
        {
            return self->m_peerLink && self->m_peerLink->PeerSupportsSymmetricV2();
        }
        return false;
    };
    cbs.onPooledModeForClockSync = [weakSelf](bool pooledActive) {
        if (auto self = weakSelf.lock())
        {
            if (self->m_peerLink)
            {
                self->m_peerLink->SetClockSyncHighRate(pooledActive);
                if (pooledActive)
                {
                    self->m_peerLink->TriggerClockSyncWarmupBurst(8);
                }
            }
        }
    };
    cbs.getCalibrationDonePillRect = [weakSelf]() -> Calibration::ScreenRectPx {
        if (auto self = weakSelf.lock())
        {
            if (self->m_calibrationOverlay)
            {
                return self->m_calibrationOverlay->GetDonePillScreenRect();
            }
        }
        return Calibration::ScreenRectPx{};
    };
    cbs.hitTestCalibrationDoneButton = [weakSelf](int x, int y) -> bool {
        if (auto self = weakSelf.lock())
        {
            if (self->m_calibrationOverlay)
            {
                return self->m_calibrationOverlay->HitTestDoneButtonScreenPx(x, y);
            }
        }
        return false;
    };
    cbs.onCalibrationCursorMoved = [weakSelf](int cursorX, int cursorY, bool dragging) {
        if (auto self = weakSelf.lock())
        {
            self->HandleCalibrationCursorMovedFromEngine(cursorX, cursorY, dragging);
        }
    };
    cbs.onCalibrationHoverChanged = [weakSelf, dispatch](std::string const& seamId) {
        if (dispatch)
        {
            dispatch([weakSelf, seamId]() {
                if (auto self = weakSelf.lock())
                {
                    self->HandleCalibrationHoverChanged(seamId);
                }
            });
        }
    };
    cbs.onCalibrationSeamDragUpdate = [weakSelf, dispatch](std::string const& seamId, double deltaMm) {
        if (dispatch)
        {
            dispatch([weakSelf, seamId, deltaMm]() {
                if (auto self = weakSelf.lock())
                {
                    self->HandleCalibrationSeamDragUpdate(seamId, deltaMm);
                }
            });
        }
    };
    cbs.onCalibrationSeamDragEnd = [weakSelf, dispatch](std::string const& seamId, double finalDeltaMm) {
        if (dispatch)
        {
            dispatch([weakSelf, seamId, finalDeltaMm]() {
                if (auto self = weakSelf.lock())
                {
                    self->HandleCalibrationSeamDragEnd(seamId, finalDeltaMm);
                }
            });
        }
    };
    cbs.onCalibrationFinishRequested = [weakSelf, dispatch]() {
        if (dispatch)
        {
            dispatch([weakSelf]() {
                if (auto self = weakSelf.lock())
                {
                    self->FinishScreenCalibration();
                }
            });
        }
    };
    cbs.onCalibrationEscExitRequested = [weakSelf, dispatch]() {
        if (dispatch)
        {
            dispatch([weakSelf]() {
                if (auto self = weakSelf.lock())
                {
                    self->HandleCalibrationEscExit();
                }
            });
        }
    };
    cbs.onCalibrationAbortRequested = [weakSelf, dispatch](std::string const& reason) {
        if (dispatch)
        {
            dispatch([weakSelf, reason]() {
                if (auto self = weakSelf.lock())
                {
                    self->AbortScreenCalibration(reason, /*notifyPeer=*/true);
                }
            });
        }
    };
    cbs.onAuthorizeDragToken = [weakSelf](
        std::string const& token,
        std::string const& dragId,
        std::vector<std::filesystem::path> const& paths) {
        if (auto self = weakSelf.lock())
        {
            if (self->m_clipSync)
            {
                self->m_clipSync->AuthorizeDragToken(token, dragId, paths);
            }
        }
    };
    cbs.onRevokeDragToken = [weakSelf](std::string const& dragId) {
        if (auto self = weakSelf.lock())
        {
            if (self->m_clipSync)
            {
                self->m_clipSync->RevokeDragToken(dragId);
            }
        }
    };
    cbs.onClearRemoteDragSession = [weakSelf, dispatch]() {
        if (dispatch)
        {
            dispatch([weakSelf]() {
                if (auto self = weakSelf.lock())
                {
                    if (self->m_clipSync)
                    {
                        self->m_clipSync->ClearRemoteDragSession();
                    }
                }
            });
        }
    };
    cbs.onCommitReverseInboundDrag = [weakSelf, dispatch](
        ClipboardSync::DragSessionSyncPayload const& drag,
        int dropX,
        int dropY) {
        if (dispatch)
        {
            dispatch([weakSelf, drag, dropX, dropY]() {
                if (auto self = weakSelf.lock())
                {
                    if (self->m_clipSync)
                    {
                        self->m_clipSync->TriggerReverseDragDropReceive(drag, dropX, dropY);
                    }
                }
            });
        }
    };
    cbs.onRemoteBrightnessKey = [weakSelf, dispatch](int direction, bool isRepeat, bool released) {
        if (dispatch)
        {
            dispatch([weakSelf, direction, isRepeat, released]() {
                if (auto self = weakSelf.lock())
                {
                    self->HandleRemoteBrightnessKeyFromSoftKvm(direction, isRepeat, released);
                }
            });
        }
    };
    cbs.onRemoteVolumeKey = [weakSelf, dispatch](uint32_t vk, bool isRepeat, bool isRemoteFocus) {
        if (dispatch)
        {
            dispatch([weakSelf, vk, isRepeat, isRemoteFocus]() {
                if (auto self = weakSelf.lock())
                {
                    self->HandleRemoteVolumeKeyFromSoftKvm(vk, isRepeat, isRemoteFocus);
                }
            });
        }
    };

    if (m_calibrationOverlay)
    {
        m_calibrationOverlay->SetOnFinishClicked([weakSelf, dispatch]() {
            if (dispatch)
            {
                dispatch([weakSelf]() {
                    if (auto self = weakSelf.lock())
                    {
                        self->FinishScreenCalibration();
                    }
                });
            }
        });
    }

    RefreshDdcDisplayKeyMap();
    m_softKvm->SetBackendPreference(m_kvmEngineV3Enabled);
    m_softKvm->SetRustDdcExecuteCallback(
        [weakSelf, dispatch](
            std::string_view displayKey,
            uint8_t vcpCode,
            uint16_t value,
            std::string& outError) -> bool {
            if (displayKey.empty() || vcpCode == 0u)
            {
                outError = "invalid_ddc_arg";
                return false;
            }
            if (!dispatch)
            {
                outError = "dispatch_unavailable";
                return false;
            }
            auto self = weakSelf.lock();
            if (!self)
            {
                outError = "app_state_destroyed";
                return false;
            }
            std::wstring const keyW = Util::Utf8ToWide(std::string(displayKey));
            std::wstring const normKey = OffHostDisconnect::Detail::NormalizeDisplayKey(keyW);
            bool displayExists = false;
            {
                std::lock_guard<std::mutex> lk(self->m_ddcDisplayKeyMapMutex);
                auto it = self->m_ddcDisplayKeyMap.find(normKey);
                displayExists = (it != self->m_ddcDisplayKeyMap.end() && !it->second.empty());
            }
            if (!displayExists)
            {
                outError = "display_not_found";
                return false;
            }
            dispatch([weakSelf, keyW, vcpCode, value]() {
                auto lockedSelf = weakSelf.lock();
                if (!lockedSelf) return;
                std::wstring gdi;
                for (auto const& disp : lockedSelf->m_displays)
                {
                    if (OffHostDisconnect::Detail::DisplayKeysEqual(disp.stableKey, keyW))
                    {
                        gdi = disp.gdiDeviceName;
                        break;
                    }
                }
                if (gdi.empty()) return;
                lockedSelf->EnsureDdcManager();
                lockedSelf->m_ddcManager->WriteVcpAsync(keyW, gdi, vcpCode, static_cast<uint32_t>(value), {});
            });
            return true;
        });

    m_softKvm->Start(m_softKvmConfig, m_peerConfig.localHostId, std::move(cbs));
    m_softKvm->SetCrossMouseSpeedScale(m_crossMouseSpeed.percent / 100.0);
    m_softKvm->SetBrightnessHotkeyMatcher(m_brightnessHotkeyMatcher);
    m_softKvm->SetCaptureVolumeKeys(m_captureVolumeKeysEnabled);
    if (m_peerLink)
    {
        m_peerLink->AttachSynergyBridge(
            m_softKvm->ActiveBackend() == MiDisplay::Synergy::KvmEngineBackend::RustCoreV3
                ? m_softKvm->SynergyBridge()
                : nullptr);
    }
    SyncSoftKvmContext();
    Notify();
    MaybePromptFirstRunSystemAuth();
}

void AppState::SyncSoftKvmContext()
{
    if (!m_softKvm) return;
    if (m_peerState.controlConnected)
    {
        std::string peerHostId = m_peerTopology.has_value() ? m_peerTopology->hostId : std::string{};
        std::string peerOs = m_peerTopology.has_value() ? m_peerTopology->os : std::string{};
        std::string peerName = m_peerTopology.has_value() ? m_peerTopology->hostName : std::string{};
        if (peerHostId.empty()) peerHostId = m_peerState.peerHostId;
        if (peerOs.empty()) peerOs = m_peerState.peerOs;
        if (peerName.empty()) peerName = m_peerState.peerHostName;
        if (m_peerConfig.trustedPeer.has_value())
        {
            if (peerHostId.empty()) peerHostId = m_peerConfig.trustedPeer->peerHostId;
            if (peerOs.empty()) peerOs = m_peerConfig.trustedPeer->peerOs;
            if (peerName.empty()) peerName = m_peerConfig.trustedPeer->peerHostName;
        }
        m_softKvm->SetKnownPeerInfo(peerHostId, peerOs, peerName);
    }
    else
    {
        m_softKvm->SetKnownPeerInfo("", "", "");
    }
    auto localTopo = BuildLocalPeerTopology();
    m_softKvm->UpdateUnifiedTopologyContext(
        m_peerState.controlConnected,
        localTopo,
        m_peerTopology,
        m_peerConfig.unifiedLayout);
    SyncSoftKvmPollingQuality();
    UpdateLocalSeamWarpTopology();
}

void AppState::SyncSoftKvmPollingQuality()
{
    if (!m_softKvm) return;
    SoftKvm::LinkPollingInput input{};
    input.nowMs = static_cast<int64_t>(MonotonicNowMs());
    if (m_peerState.controlConnected)
    {
        input.localWired = m_peerState.activeIsWired
            || (m_peerState.activeLocalTransport == PeerLink::TransportKind::Wired);

        PeerLink::TransportKind peerKind = m_peerState.peerTransport;
        if (m_peerTopology.has_value())
        {
            if (m_peerTopology->localTransport == "wired") peerKind = PeerLink::TransportKind::Wired;
            else if (m_peerTopology->localTransport == "wifi") peerKind = PeerLink::TransportKind::Wifi;
        }
        input.peerWired = (peerKind == PeerLink::TransportKind::Wired);
        input.peerUnknown = (peerKind == PeerLink::TransportKind::Unknown);
        input.isLinkLocal = m_peerState.activeIsLinkLocal
            || m_peerState.isLinkLocal
            || (m_peerTopology.has_value() && m_peerTopology->localLinkLocal);

        input.rttStats.sampleCount = m_peerState.rttSampleCount;
        input.rttStats.latestMs = m_peerState.rttLatestMs;
        input.rttStats.medianMs = m_peerState.rttMedianMs;
        input.rttStats.maxMs = m_peerState.rttMaxMs;
        input.rttStats.spikeCount = m_peerState.rttSpikeCount;
    }
    else
    {
        input.peerUnknown = true;
    }
    m_softKvm->UpdateLinkPollingQuality(input);
}

void AppState::ToggleKvmCrossing()
{
    if (!m_softKvm) return;
    m_softKvm->ToggleCrossingMode();
    Notify();
}

void AppState::ToggleKvmCursorLock()
{
    if (!m_softKvm) return;
    m_softKvm->ToggleCursorLock();
    Notify();
}

void AppState::ReclaimKvmCursor()
{
    if (!m_softKvm) return;
    m_softKvm->ReclaimCursorToController();
    Notify();
}

void AppState::SelectMouseSpeedPeer(std::string const& peerId)
{
    if (peerId == m_mouseSpeedPeerId) return;
    m_mouseSpeedPublishPending = false;
    FlushMouseSpeedChanges(true);
    m_lastSentMouseTopology.reset();
    m_mouseSpeedPeerId = peerId;
    m_crossMouseSpeed = Config::LoadCrossMouseSpeed(LocalPeerHostId(), peerId);
    if (m_softKvm) m_softKvm->SetCrossMouseSpeedScale(m_crossMouseSpeed.percent / 100.0);
}

void AppState::ScheduleMouseSpeedChange(bool local)
{
    // A newer inbound edit supersedes a pending local one. Never echo it.
    m_mouseSpeedPublishPending = local;
    bool const alreadyScheduled = m_mouseSpeedSaveDeadlineMs != 0;
    m_mouseSpeedSaveDeadlineMs = MonotonicNowMs() + 250;
    if (!alreadyScheduled && (!OnMouseSpeedTimerNeeded || !OnMouseSpeedTimerNeeded(true)))
        FlushMouseSpeedChanges(true);
}

void AppState::FlushMouseSpeedChanges(bool force)
{
    if (!m_mouseSpeedSaveDeadlineMs) return;
    if (std::exchange(m_mouseSpeedPublishPending, false) && !m_shutdownPrepared) PublishMouseSpeed();
    if (!force && MonotonicNowMs() < m_mouseSpeedSaveDeadlineMs) return;
    m_mouseSpeedSaveDeadlineMs = 0;
    if (OnMouseSpeedTimerNeeded) OnMouseSpeedTimerNeeded(false);
    if (!Config::SaveCrossMouseSpeed(LocalPeerHostId(), m_mouseSpeedPeerId, m_crossMouseSpeed))
        MiDisplay::AppLogger::Shared().Warn("Failed to persist peer mouse speed", MiDisplay::LogCategory::Topology);
}

void AppState::PublishMouseSpeed()
{
    if (!m_peerLink || !m_peerState.controlConnected || m_mouseSpeedPeerId.empty()
        || m_mouseSpeedPeerId != m_peerState.peerHostId) return;
    if (!m_lastSentMouseTopology)
    {
        SendPeerTopologyIfConnected();
        return;
    }
    auto& topo = *m_lastSentMouseTopology;
    topo.systemMouseSpeedScale = m_systemMouseSpeedScale;
    if (m_crossMouseSpeed.IsValid()) topo.crossMouseSpeed = m_crossMouseSpeed;
    m_peerLink->SendTopologyHello(PeerProtocol::SerializePeerHostTopology(topo),
        m_lastPeerControlSessionGen, m_mouseSpeedPeerId);
}

void AppState::RefreshSystemMouseSpeed()
{
    int speed{};
    if (!SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0)) return;
    auto scale = PeerProtocol::WindowsMouseSpeedScale(static_cast<uint32_t>(speed));
    if (!scale || scale == m_systemMouseSpeedScale) return;
    m_systemMouseSpeedScale = scale;
    PublishMouseSpeed();
    if (OnMouseSpeedChanged) OnMouseSpeedChanged();
}

std::optional<uint32_t> AppState::CrossMouseSpeedPercent() const noexcept
{
    if (!m_peerTopology || !m_peerTopology->rawUnscaledMouseDeltaSupported
        || m_peerTopology->hostId != m_mouseSpeedPeerId || m_mouseSpeedPeerId.empty()
        || m_mouseSpeedPeerId != m_peerState.peerHostId || !KvmCanToggle()) return std::nullopt;
    return m_crossMouseSpeed.percent;
}

std::optional<uint32_t> AppState::SourceMouseSpeedPercent() const noexcept
{
    if (m_softKvm && m_peerState.controlConnected && m_softKvm->IsPeerMouseSource())
    {
        if (!m_peerTopology || m_peerTopology->hostId != m_peerState.peerHostId) return std::nullopt;
        return PeerProtocol::MouseSpeedMarker(m_peerTopology->systemMouseSpeedScale);
    }
    return PeerProtocol::MouseSpeedMarker(m_systemMouseSpeedScale);
}

bool AppState::SetCrossMouseSpeedPercent(uint32_t percent)
{
    if (percent < 25 || percent > 200 || !CrossMouseSpeedPercent() || !KvmCrossingActive()
        || !m_peerLink || !m_peerLink->IsCurrentSession(false, m_lastPeerControlSessionGen)) return false;
    if (percent == m_crossMouseSpeed.percent) return true;
    auto const local = LocalPeerHostId();
    PeerProtocol::CrossMouseSpeed next{ percent, m_peerLink->CanonicalNowMs(m_crossMouseSpeed.updatedAtMs), local };
    if (!next.ShouldReplace(m_crossMouseSpeed, local, m_mouseSpeedPeerId)) return false;
    m_crossMouseSpeed = std::move(next);
    m_softKvm->SetCrossMouseSpeedScale(percent / 100.0);
    ScheduleMouseSpeedChange(true);
    if (OnMouseSpeedChanged) OnMouseSpeedChanged();
    return true;
}

bool AppState::KvmCrossingActive() const noexcept
{
    return m_softKvm && m_softKvm->IsCrossingActive();
}

bool AppState::KvmCursorLockedOnPeer() const noexcept
{
    return m_softKvm && m_softKvm->IsCursorLockedOnScreen();
}

bool AppState::KvmCanToggle() const noexcept
{
    return m_softKvm && m_softKvmConfig.enabled
        && m_peerState.paired && m_peerState.controlConnected;
}

int AppState::KvmPollingRateHz() const noexcept
{
    return m_softKvm ? m_softKvm->EffectivePollingRateHz() : 0;
}

std::string AppState::KvmActiveFocusHostId() const
{
    return m_softKvm ? m_softKvm->ActiveFocusHostId() : std::string{};
}

MiDisplay::Synergy::RustSynergyBridge* AppState::SynergyBridge() noexcept
{
    return m_softKvm ? m_softKvm->SynergyBridge() : nullptr;
}

MiDisplay::Synergy::RustSynergyBridge const* AppState::SynergyBridge() const noexcept
{
    return m_softKvm ? m_softKvm->SynergyBridge() : nullptr;
}

std::wstring AppState::KvmPeerDisplayName() const
{
    std::string name;
    if (m_peerTopology.has_value() && !m_peerTopology->hostName.empty())
    {
        name = m_peerTopology->hostName;
    }
    else if (!m_peerState.peerHostName.empty())
    {
        name = m_peerState.peerHostName;
    }
    else if (m_peerConfig.trustedPeer.has_value() && !m_peerConfig.trustedPeer->peerHostName.empty())
    {
        name = m_peerConfig.trustedPeer->peerHostName;
    }
    return name.empty() ? std::wstring(L"对端设备") : Util::Utf8ToWide(name);
}

int AppState::ActiveTransferProgressPercent() const
{
    if (!m_clipSync) return -1;
    auto transfers = m_clipSync->GetTransferSnapshots();
    int runningCount = 0;
    uint64_t runningBytesDone = 0;
    uint64_t runningTotalBytes = 0;
    int runningPercentSum = 0;
    int runningKnownCount = 0;
    for (auto const& t : transfers)
    {
        if (t.phase == ClipboardSync::TransferPhase::Running)
        {
            ++runningCount;
            if (t.manifestFinal)
            {
                ++runningKnownCount;
                runningPercentSum += std::clamp(t.percent, 0, 100);
                if (t.totalBytes > 0)
                {
                    runningBytesDone += std::min(t.bytesDone, t.totalBytes);
                    runningTotalBytes += t.totalBytes;
                }
            }
        }
    }
    if (runningCount <= 0) return -1;
    if (runningTotalBytes > 0)
    {
        return std::clamp(static_cast<int>((runningBytesDone * 100ULL) / runningTotalBytes), 0, 100);
    }
    if (runningKnownCount > 0)
    {
        return std::clamp(runningPercentSum / runningKnownCount, 0, 100);
    }
    return 0;
}

void AppState::MaybeNotifySoftKvmAfterSwitchAway(MonitorEntry const& entry, int sourceId, bool isDdcSwitch)
{
    if (!m_softKvm || !m_softKvmConfig.enabled)
    {
        return;
    }

    if (!isDdcSwitch
        && ((entry.lockedLocalPort.has_value() && *entry.lockedLocalPort == sourceId)
            || (entry.pinnedLocalPort.has_value() && *entry.pinnedLocalPort == sourceId)))
    {
        return;
    }

    bool switchingAway = false;
    std::string targetPeerDisplayKey;

    if (!isDdcSwitch)
    {
        std::string peerOs = m_peerTopology.has_value() ? m_peerTopology->os : m_peerState.peerOs;
        if (peerOs.empty() && m_peerConfig.trustedPeer.has_value())
        {
            peerOs = m_peerConfig.trustedPeer->peerOs;
        }
        bool const peerIsWindows = (PeerProtocol::NormalizeOsTag(peerOs) == "windows");

        if (entry.peerClaimedPorts.contains(sourceId))
        {
            // 在线 PeerLink 明确声明目标端口归属对端（支持 Win↔Mac 异构与 Win↔Win 同构，含对端软断开 DP 口）
            switchingAway = true;
        }
        else if (auto itHost = entry.portHosts.find(sourceId); itHost != entry.portHosts.end())
        {
            if (!peerIsWindows)
            {
                // 异构 Win↔Mac：portHosts 已明确标注目标端口所属主机时仅确认为对端 Mac 才移交，防止切到第三方设备误触发
                switchingAway = (itHost->second == BleProtocol::ConnectedHostOS::Mac);
            }
            else if (entry.lockedLocalPort.has_value() && *entry.lockedLocalPort != sourceId)
            {
                switchingAway = true;
            }
            else if (entry.pinnedLocalPort.has_value() && *entry.pinnedLocalPort != sourceId)
            {
                switchingAway = true;
            }
        }
        else if (entry.lockedLocalPort.has_value() && *entry.lockedLocalPort != sourceId)
        {
            switchingAway = true;
        }
        else if (entry.pinnedLocalPort.has_value() && *entry.pinnedLocalPort != sourceId)
        {
            switchingAway = true;
        }

        if (switchingAway && m_peerTopology.has_value())
        {
            auto normLocalSmartId = BleProtocol::NormalizeDeviceId(entry.profile.bleDeviceId);
            if (normLocalSmartId.has_value() && !normLocalSmartId->empty())
            {
                for (auto const& pd : m_peerTopology->displays)
                {
                    if (!pd.isActive) continue;
                    auto normPeerSmartId = BleProtocol::NormalizeDeviceId(pd.smartMonitorId);
                    if (normPeerSmartId.has_value() && *normPeerSmartId == *normLocalSmartId)
                    {
                        targetPeerDisplayKey = pd.displayKey;
                        break;
                    }
                }
            }
            if (targetPeerDisplayKey.empty() && entry.hasPhysicalDisplay && !entry.physicalDisplayKey.empty())
            {
                std::wstring edidWide = SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(entry.physicalDisplayKey);
                std::string localPnp = PeerLayout::NormalizePnpId(Util::WideToUtf8(edidWide));
                uint32_t localSerial = 0;
                if (auto const* cachedDisp = FindCachedDisplay(entry.physicalDisplayKey))
                {
                    localSerial = cachedDisp->edidSerialNumber;
                    if (localPnp.empty())
                    {
                        localPnp = PeerLayout::NormalizePnpId(Util::WideToUtf8(cachedDisp->EdidHardwareId()));
                    }
                }
                if (!localPnp.empty() && localSerial != 0)
                {
                    for (auto const& pd : m_peerTopology->displays)
                    {
                        if (!pd.isActive) continue;
                        if (pd.serialNumber == localSerial && PeerLayout::NormalizePnpId(pd.pnpId) == localPnp)
                        {
                            targetPeerDisplayKey = pd.displayKey;
                            break;
                        }
                    }
                }
            }
        }
    }
    else
    {
        if (entry.extPref.anchoredLocalInputCode.has_value()
            && *entry.extPref.anchoredLocalInputCode != 0
            && static_cast<int>(*entry.extPref.anchoredLocalInputCode) != sourceId)
        {
            switchingAway = true;
        }
        auto itLearned = m_peerLearnedInputByDisplayKey.find(entry.physicalDisplayKey);
        if (itLearned != m_peerLearnedInputByDisplayKey.end()
            && itLearned->second != 0
            && static_cast<int>(itLearned->second) == sourceId)
        {
            switchingAway = true;
        }

        if (m_peerTopology.has_value() && !entry.physicalDisplayKey.empty())
        {
            std::wstring edidWide = SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(entry.physicalDisplayKey);
            std::string localPnp = PeerLayout::NormalizePnpId(Util::WideToUtf8(edidWide));
            uint32_t localSerial = 0;
            if (auto const* cachedDisp = FindCachedDisplay(entry.physicalDisplayKey))
            {
                localSerial = cachedDisp->edidSerialNumber;
                if (localPnp.empty())
                {
                    localPnp = PeerLayout::NormalizePnpId(Util::WideToUtf8(cachedDisp->EdidHardwareId()));
                }
            }
            if (!localPnp.empty() && localSerial != 0)
            {
                for (auto const& pd : m_peerTopology->displays)
                {
                    if (pd.serialNumber == localSerial && PeerLayout::NormalizePnpId(pd.pnpId) == localPnp)
                    {
                        if (pd.anchoredVcp60 > 0 && pd.anchoredVcp60 == sourceId)
                        {
                            switchingAway = true;
                        }
                        if (pd.isActive && targetPeerDisplayKey.empty())
                        {
                            targetPeerDisplayKey = pd.displayKey;
                        }
                    }
                }
            }
        }
    }

    if (!switchingAway)
    {
        return;
    }

    auto const localTopo = BuildLocalPeerTopology();
    int remainingLocalActiveCount = 0;
    for (auto const& d : localTopo.displays)
    {
        if (!d.isActive) continue;
        if (!entry.physicalDisplayKey.empty()
            && OffHostDisconnect::Detail::DisplayKeysEqual(Util::Utf8ToWide(d.displayKey), entry.physicalDisplayKey))
        {
            continue;
        }
        ++remainingLocalActiveCount;
    }
    bool const willLeaveLocalZero = (remainingLocalActiveCount == 0);
    if (m_softKvmConfig.followFocusOnInputSwitch || willLeaveLocalZero)
    {
        m_softKvm->NotifyLocalSwitchedDisplayToPeer(
            targetPeerDisplayKey,
            /*forceHandoff=*/willLeaveLocalZero);
    }
}

void AppState::ReloadSoftKvmConfig()
{
    m_softKvmConfig = Config::LoadSoftKvmConfig();
    m_kvmEngineV3Enabled = MiDisplay::Synergy::LoadPersistedKvmEngineV3Enabled(true);
    if (m_softKvm)
    {
        m_softKvm->SetBackendPreference(m_kvmEngineV3Enabled);
        if (m_peerLink)
        {
            m_peerLink->AttachSynergyBridge(
                m_softKvm->ActiveBackend() == MiDisplay::Synergy::KvmEngineBackend::RustCoreV3
                    ? m_softKvm->SynergyBridge()
                    : nullptr);
        }
        SoftKvm::SoftKvmConfig effective = m_softKvmConfig;
        if (m_softKvmHotkeySuspended)
        {
            effective.enabled = false;
        }
        m_softKvm->UpdateConfig(effective);
    }
    Notify();
}

void AppState::SetSoftKvmHotkeySuspended(bool suspended)
{
    if (m_softKvmHotkeySuspended == suspended)
    {
        return;
    }
    m_softKvmHotkeySuspended = suspended;
    if (m_softKvm)
    {
        SoftKvm::SoftKvmConfig effective = m_softKvmConfig;
        if (m_softKvmHotkeySuspended)
        {
            effective.enabled = false;
        }
        m_softKvm->UpdateConfig(effective);
    }
}

void AppState::SetSoftKvmBrightnessHotkeyMatcher(SoftKvm::BrightnessHotkeyMatcher const& matcher)
{
    m_brightnessHotkeyMatcher = matcher;
    if (m_softKvm)
    {
        m_softKvm->SetBrightnessHotkeyMatcher(matcher);
    }
}

void AppState::SetCaptureVolumeKeys(bool enabled)
{
    m_captureVolumeKeysEnabled = enabled;
    if (m_softKvm)
    {
        m_softKvm->SetCaptureVolumeKeys(enabled);
    }
}

void AppState::SetKvmEngineV3Enabled(bool enabled)
{
    m_kvmEngineV3Enabled = enabled;
    (void)MiDisplay::Synergy::SavePersistedKvmEngineV3Enabled(enabled);
    if (m_softKvm)
    {
        m_softKvm->SetBackendPreference(enabled);
        if (m_peerLink)
        {
            m_peerLink->AttachSynergyBridge(
                m_softKvm->ActiveBackend() == MiDisplay::Synergy::KvmEngineBackend::RustCoreV3
                    ? m_softKvm->SynergyBridge()
                    : nullptr);
        }
    }
    Notify();
}

void AppState::SyncRustDisplaySyncDiagnostics(
    std::vector<OffHostDisconnect::MonitorEvaluationInput> const& inputs,
    uint64_t nowMs)
{
    if (!m_softKvm
        || m_softKvm->ActiveBackend() != MiDisplay::Synergy::KvmEngineBackend::RustCoreV3)
    {
        return;
    }
    auto* bridge = m_softKvm->SynergyBridge();
    if (!bridge || !bridge->IsInitialized())
    {
        return;
    }

    auto escapeJson = [](std::string_view src) -> std::string {
        std::string out;
        out.reserve(src.size() + 4u);
        for (char ch : src)
        {
            unsigned char const uc = static_cast<unsigned char>(ch);
            if (ch == '"' || ch == '\\') { out.push_back('\\'); out.push_back(ch); }
            else if (ch == '\n') out.append("\\n");
            else if (ch == '\r') out.append("\\r");
            else if (ch == '\t') out.append("\\t");
            else if (uc < 0x20u)
            {
                char buf[8]{};
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(uc));
                out.append(buf);
            }
            else out.push_back(ch);
        }
        return out;
    };

    auto findDisplayId = [this](std::wstring const& key) -> std::optional<uint32_t> {
        if (key.empty()) return std::nullopt;
        for (size_t i = 0; i < m_displays.size(); ++i)
        {
            if (OffHostDisconnect::Detail::DisplayKeysEqual(m_displays[i].stableKey, key))
            {
                return static_cast<uint32_t>(i + 1u);
            }
        }
        return std::nullopt;
    };

    std::string req;
    req.reserve(512u);
    req.append("{\"cmd\":\"off_host_eval\",\"feature_enabled\":");
    req.append(m_offHostAutoDisconnectEnabled ? "true" : "false");
    req.append(",\"is_topology_rebuild_active\":false,\"current_displays\":[");
    for (size_t i = 0; i < m_displays.size(); ++i)
    {
        if (i > 0u) req.push_back(',');
        req.append("{\"display_id\":");
        req.append(std::to_string(static_cast<uint32_t>(i + 1u)));
        req.append(",\"is_active\":true,\"is_physical\":true,\"is_builtin\":");
        req.append(m_displays[i].isBuiltin ? "true" : "false");
        req.push_back('}');
    }
    req.append("],\"monitors\":[");
    auto appendOptU16 = [&req](std::optional<int> const& opt) {
        if (opt.has_value() && *opt >= 0 && *opt <= 65535)
        {
            req.append(std::to_string(*opt));
        }
        else
        {
            req.append("null");
        }
    };

    for (size_t i = 0; i < inputs.size(); ++i)
    {
        auto const& in = inputs[i];
        if (i > 0u) req.push_back(',');
        req.append("{\"monitor_id\":\"");
        req.append(escapeJson(in.monitorId));
        req.append("\",\"linked_display_id\":");
        std::optional<uint32_t> const did = findDisplayId(
            in.hasPhysicalDisplay ? in.physicalDisplayKey : in.pinnedDisplayKey);
        req.append(did.has_value() ? std::to_string(*did) : std::string("null"));
        req.append(",\"is_online\":");
        req.append(in.isOnline ? "true" : "false");
        req.append(",\"current_source\":");
        appendOptU16(in.currentSource);
        req.append(",\"pending_local_switch_target\":");
        appendOptU16(in.pendingLocalSwitchTarget);
        req.append(",\"locked_local_port\":");
        appendOptU16(in.lockedLocalPort);
        req.append(",\"pinned_local_port\":");
        appendOptU16(in.pinnedLocalPort);
        req.append(",\"peer_confirmed_active_on_peer\":");
        req.append(in.peerConfirmedActiveOnPeer ? "true" : "false");
        req.push_back('}');
    }
    req.append("],\"now_ms\":");
    req.append(std::to_string(static_cast<int64_t>(nowMs)));
    req.push_back('}');

    std::string resp;
    (void)bridge->DisplayCommandJson(req, resp);
}

void AppState::SetElevatedStartupTaskEnabled(bool enabled)
{
    // M2: 移出 UI / 托盘主线程，在后台线程异步执行 UAC / schtasks 并经回调回传状态，彻底消除界面卡顿
    bool expected = false;
    if (!m_elevatedTaskBusy.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
    {
        return;
    }

    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    try
    {
        std::thread([weakSelf, dispatch, enabled] {
            (void)SoftKvm::SetElevatedStartupTaskEnabled(enabled);
            bool const elevated = SoftKvm::IsCurrentProcessElevated();
            bool const installed = SoftKvm::IsElevatedStartupTaskInstalled();
            dispatch([weakSelf, elevated, installed] {
                if (auto self = weakSelf.lock())
                {
                    self->m_processElevated = elevated;
                    self->m_elevatedTaskInstalled = installed;
                    self->m_elevatedTaskBusy.store(false, std::memory_order_release);
                    self->Notify();
                }
            });
        }).detach();
    }
    catch (...)
    {
        m_elevatedTaskBusy.store(false, std::memory_order_release);
    }
}

void AppState::SetInputServiceEnabled(bool enabled)
{
    if (m_inputServiceBusy)
    {
        return;
    }
    m_inputServiceBusy = true;
    Notify();

    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    try
    {
        std::thread([weakSelf, dispatch, enabled] {
            std::wstring err;
            bool const ok = enabled
                ? SoftKvm::InstallOrUpdateInputService(&err)
                : SoftKvm::UninstallInputService(&err);
            if (!ok && !err.empty())
            {
                MiDisplay::AppLogger::Shared().Warn(
                    (enabled ? "启用系统输入服务失败: " : "关闭系统输入服务失败: ") + Util::WideToUtf8(err),
                    MiDisplay::LogCategory::Input);
            }
            SoftKvm::InputServiceStatus const queried = SoftKvm::QueryInputServiceStatus();
            bool const fwAllowed = SoftKvm::IsFirewallRulesAllowed();
            if (dispatch)
            {
                dispatch([weakSelf, queried, fwAllowed] {
                    if (auto self = weakSelf.lock())
                    {
                        if (self->m_softKvm)
                        {
                            self->m_softKvm->RefreshInputServiceConnection();
                            auto engineStatus = self->m_softKvm->GetInputServiceStatus();
                            self->m_inputServiceStatus = engineStatus.connected ? engineStatus : queried;
                        }
                        else
                        {
                            self->m_inputServiceStatus = queried;
                        }
                        self->m_firewallAllowed = fwAllowed;
                        self->m_inputServiceBusy = false;
                        self->Notify();
                    }
                });
            }
        }).detach();
    }
    catch (...)
    {
        m_inputServiceBusy = false;
        Notify();
    }
}

void AppState::UpdateInputService()
{
    if (m_inputServiceBusy)
    {
        return;
    }
    m_inputServiceBusy = true;
    Notify();

    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    try
    {
        std::thread([weakSelf, dispatch] {
            std::wstring err;
            bool const ok = SoftKvm::InstallOrUpdateInputService(&err);
            if (!ok && !err.empty())
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "更新系统输入服务失败: " + Util::WideToUtf8(err),
                    MiDisplay::LogCategory::Input);
            }
            SoftKvm::InputServiceStatus const queried = SoftKvm::QueryInputServiceStatus();
            bool const fwAllowed = SoftKvm::IsFirewallRulesAllowed();
            if (dispatch)
            {
                dispatch([weakSelf, queried, fwAllowed] {
                    if (auto self = weakSelf.lock())
                    {
                        if (self->m_softKvm)
                        {
                            self->m_softKvm->RefreshInputServiceConnection();
                            auto engineStatus = self->m_softKvm->GetInputServiceStatus();
                            self->m_inputServiceStatus = engineStatus.connected ? engineStatus : queried;
                        }
                        else
                        {
                            self->m_inputServiceStatus = queried;
                        }
                        self->m_firewallAllowed = fwAllowed;
                        self->m_inputServiceBusy = false;
                        self->Notify();
                    }
                });
            }
        }).detach();
    }
    catch (...)
    {
        m_inputServiceBusy = false;
        Notify();
    }
}

void AppState::AllowFirewallRules()
{
    if (m_firewallBusy)
    {
        return;
    }
    m_firewallBusy = true;
    Notify();

    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    try
    {
        std::thread([weakSelf, dispatch] {
            std::wstring err;
            bool const ok = SoftKvm::AllowFirewallRules(&err);
            if (!ok && !err.empty())
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "放行防火墙协同端口失败: " + Util::WideToUtf8(err),
                    MiDisplay::LogCategory::Input);
            }
            bool const fwAllowed = SoftKvm::IsFirewallRulesAllowed();
            if (dispatch)
            {
                dispatch([weakSelf, fwAllowed, ok] {
                    if (auto self = weakSelf.lock())
                    {
                        self->m_firewallAllowed = fwAllowed;
                        self->m_firewallBusy = false;
                        self->Notify();
                        if (ok && fwAllowed)
                        {
                            self->ScanPeersNow();
                        }
                    }
                });
            }
        }).detach();
    }
    catch (...)
    {
        m_firewallBusy = false;
        Notify();
    }
}

void AppState::RefreshSystemPermissionsAsync()
{
    if (m_permissionsProbeInFlight.exchange(true))
    {
        return;
    }
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    try
    {
        std::thread([weakSelf, dispatch]() {
            SoftKvm::InputServiceStatus const queried = SoftKvm::QueryInputServiceStatus();
            bool const fwAllowed = MiDisplay::Firewall::AreMiDisplayFirewallRulesAllowed();
            if (dispatch)
            {
                dispatch([weakSelf, queried, fwAllowed]() {
                    if (auto self = weakSelf.lock())
                    {
                        self->m_permissionsProbeInFlight.store(false);
                        if (self->m_softKvm)
                        {
                            self->m_softKvm->RefreshInputServiceConnection();
                            auto engineStatus = self->m_softKvm->GetInputServiceStatus();
                            self->m_inputServiceStatus = engineStatus.connected ? engineStatus : queried;
                        }
                        else
                        {
                            self->m_inputServiceStatus = queried;
                        }
                        self->m_firewallAllowed = fwAllowed;
                        self->Notify();
                    }
                });
            }
            else if (auto self = weakSelf.lock())
            {
                self->m_permissionsProbeInFlight.store(false);
            }
        }).detach();
    }
    catch (...)
    {
        m_permissionsProbeInFlight.store(false);
    }
}

std::vector<AppState::MonitorDetailItem> AppState::GetAllMonitorDetails() const
{
    std::vector<MonitorDetailItem> out;
    int const count = std::min(static_cast<int>(m_monitors.size()), TrayProtocol::MaxMonitors);
    out.reserve(static_cast<size_t>(count));

    for (int i = 0; i < count; ++i)
    {
        auto const& entry = m_monitors[static_cast<size_t>(i)];
        if (!entry) continue;

        MonitorDetailItem item{};
        item.slotIndex = i;
        item.monitorId = entry->profile.id;
        item.stableKey = !entry->physicalDisplayKey.empty()
            ? entry->physicalDisplayKey
            : entry->pinnedDisplayKey;
        item.isSmart = (entry->backendKind == SystemDisplay::DisplayBackendKind::Smart);
        item.isDdc = (entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc);
        item.online = IsEntryOnline(*entry);
        item.ddcBlindWrite = (entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc
            && entry->ddcBrightness.writeOnlyBlindFallback);
        item.ddcProbing = entry->ddcProbing;
        item.supportsDdcInput = (entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc
            && entry->ddcInputSupported);
        item.supportsContrast = (entry->controlTier == SystemDisplay::DisplayControlTier::Tier2Ddc
            && entry->ddcContrast.supported);
        item.contrast = entry->ddcContrast.cachedPercent;
        item.anchoredLocalInputCode = entry->extPref.anchoredLocalInputCode.value_or(0);
        item.pictureMode = entry->pictureMode;
        item.localDimming = entry->localDimming;
        item.isHdrActive = item.isSmart ? entry->isHdr : entry->hdrActive;
        item.statusSummary = FormatStatusSummary(*entry);
        item.canRepairBleViaAdb = !entry->bleRepairing
            && entry->bleStatus == BleStatus::AuthFailed
            && entry->profile.HasValidAdb();
        item.bleRepairing = entry->bleRepairing;
        item.bleRepairMessage = entry->bleRepairMessage;
        item.canRelayPullBackToLocal = FindRelayPullBackCandidate(i).has_value();

        if (item.isSmart)
        {
            for (size_t k = 0; k < kSourceCount && k < item.portHostOs.size(); ++k)
            {
                auto it = entry->portHosts.find(kSourceItems[k].id);
                item.portHostOs[k] = (it != entry->portHosts.end())
                    ? static_cast<int>(it->second)
                    : static_cast<int>(BleProtocol::ConnectedHostOS::None);
            }
        }
        else if (item.isDdc)
        {
            auto peerIt = m_peerLearnedInputByDisplayKey.find(entry->physicalDisplayKey);
            uint16_t const peerAnchoredCode = (peerIt != m_peerLearnedInputByDisplayKey.end()) ? peerIt->second : 0;
            item.hasPeerDdcMatch = (peerAnchoredCode != 0);
            item.peerAnchoredInputCode = peerAnchoredCode;

            int const ddcCount = std::min(static_cast<int>(entry->ddcResolvedInputs.size()), TrayProtocol::MaxDdcInputs);
            item.ddcInputs.reserve(static_cast<size_t>(ddcCount));
            uint32_t anchoredFromResolved = 0u;
            for (int k = 0; k < ddcCount; ++k)
            {
                auto const& port = entry->ddcResolvedInputs[static_cast<size_t>(k)];
                TrayProtocol::DdcInputItem di{};
                di.code = port.code;
                di.vcpOpcode = port.vcpOpcode;
                di.isCustom = port.isCustom;
                di.isLocalAnchored = port.isLocalAnchored;
                di.isPeerAnchored = (peerAnchoredCode != 0
                    && port.vcpOpcode == DdcProtocol::kVcpInputSource
                    && port.code == peerAnchoredCode);
                CopyWideTruncated(di.label, std::size(di.label), port.label);
                if (port.isLocalAnchored && anchoredFromResolved == 0u)
                {
                    anchoredFromResolved = (static_cast<uint32_t>(port.vcpOpcode) << 16) | static_cast<uint32_t>(port.code);
                }
                item.ddcInputs.push_back(di);
            }

            if (entry->anchoredLocalInputSpec.has_value() && entry->anchoredLocalInputSpec->IsValid())
            {
                item.activeDdcInputEncoded =
                    (static_cast<uint32_t>(entry->anchoredLocalInputSpec->vcpOpcode) << 16)
                    | static_cast<uint32_t>(entry->anchoredLocalInputSpec->value);
            }
            else if (item.anchoredLocalInputCode != 0u)
            {
                item.activeDdcInputEncoded =
                    (static_cast<uint32_t>(DdcProtocol::kVcpInputSource) << 16)
                    | static_cast<uint32_t>(item.anchoredLocalInputCode);
            }
            else
            {
                item.activeDdcInputEncoded = anchoredFromResolved;
            }
        }

        out.push_back(std::move(item));
    }

    return out;
}

bool AppState::StartAcousticChirpCalibration(std::string const& outputGlobalId)
{
    if (!m_audioEngine || !m_audioEngine->IsRunning())
    {
        return false;
    }

    std::string targetId = outputGlobalId;
    std::string const localHost = LocalAudioHostId();
    auto isLocalEndpointId = [&](std::string const& id) -> bool {
        if (id.empty()) return false;
        auto sep = id.find("::");
        if (sep == std::string::npos) return true;
        return !localHost.empty() && id.compare(0, sep, localHost) == 0;
    };

    if (!isLocalEndpointId(targetId))
    {
        if (isLocalEndpointId(m_audioFocusedOutputId))
        {
            targetId = m_audioFocusedOutputId;
        }
        else
        {
            targetId = m_audioEngine->GetDefaultRenderPlatformUid();
            if (targetId.empty())
            {
                for (auto const& outEp : m_localAudioCatalog.outputs)
                {
                    if (outEp.isOnline && !outEp.globalId.empty())
                    {
                        targetId = outEp.globalId;
                        break;
                    }
                }
            }
        }
    }

    if (targetId.empty())
    {
        return false;
    }
    if (!m_audioEngine->StartAcousticChirpCalibration(targetId))
    {
        return false;
    }
    m_calibratingAudioEndpointId = targetId;
    return true;
}

AppState::AcousticCalibrationPollResult AppState::PollAcousticChirpCalibration()
{
    AcousticCalibrationPollResult res{};
    if (!m_audioEngine)
    {
        res.state = -1;
        return res;
    }
    double delayMs = 0.0;
    float snrDb = 0.0f;
    int const rc = m_audioEngine->PollAcousticChirpCalibration(delayMs, snrDb);
    res.state = rc;
    res.snrDb = snrDb;
    if (rc == 1)
    {
        if (std::isfinite(delayMs))
        {
            res.delayUs = static_cast<int32_t>(std::llround(delayMs * 1000.0));
            if (!m_calibratingAudioEndpointId.empty())
            {
                (void)m_audioEngine->SetEndpointUserAcousticOffsetMs(m_calibratingAudioEndpointId, delayMs);
                std::string const localPrefix = LocalAudioHostId() + "::";
                std::string persistUid = m_calibratingAudioEndpointId;
                if (persistUid.size() > localPrefix.size()
                    && persistUid.compare(0, localPrefix.size(), localPrefix) == 0)
                {
                    persistUid = persistUid.substr(localPrefix.size());
                }
                if (!persistUid.empty())
                {
                    (void)Config::SetAudioEndpointAcousticOffsetMs(persistUid, delayMs);
                }
            }
        }
        m_calibratingAudioEndpointId.clear();
    }
    else if (rc < 0)
    {
        m_calibratingAudioEndpointId.clear();
    }
    return res;
}

AppState::AudioSyncTelemetry AppState::GetAudioSyncTelemetry() const
{
    AudioSyncTelemetry t{};
    AudioMixer::AudioEngineBackend const backend = m_audioEngine
        ? m_audioEngine->GetAudioEngineBackend()
        : AudioMixer::ResolveAudioEngineBackendFromEnv();
    t.backend = (backend == AudioMixer::AudioEngineBackend::RustSyncV3) ? "rustSyncV3" : "legacy";

    MdCoreSnapshotPod pod{};
    bool const hasAudioPod = m_audioEngine && m_audioEngine->ReadRustSnapshotPod(pod);

    auto const combinedCatalog = BuildCombinedAudioCatalog();
    auto const onlineHostIds = OnlineAudioHostIds();
    auto const resolvedTopo = BuildResolvedPhysicalTopology();
    auto const topoAudioProj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(combinedCatalog, resolvedTopo);

    int activeRoutedOutputCount = 0;
    std::map<std::string, int> activeOutputsPerSource;
    for (auto const& d : combinedCatalog)
    {
        if (d.isInput || !d.isOnline || d.isSuspendedByDisconnect)
        {
            continue;
        }
        if (!topoAudioProj.IsEndpointVisible(d.globalId))
        {
            continue;
        }
        auto outIt = m_audioState.outputDevices.find(d.globalId);
        if (outIt == m_audioState.outputDevices.end()
            || outIt->second.muted
            || outIt->second.volume <= 0)
        {
            continue;
        }
        auto const routedHosts = AudioMixer::StateReducer::ResolveEffectiveRoutedHosts(
            m_audioState, d.globalId, onlineHostIds);
        if (routedHosts.empty())
        {
            continue;
        }
        ++activeRoutedOutputCount;
        for (auto const& srcHostId : routedHosts)
        {
            auto hIt = m_audioState.hostSources.find(srcHostId);
            bool const hostMuted = (hIt != m_audioState.hostSources.end()) && hIt->second.muted;
            int const hostVol = (hIt != m_audioState.hostSources.end()) ? hIt->second.volume : 100;
            if (!hostMuted && hostVol > 0)
            {
                ++activeOutputsPerSource[srcHostId];
            }
        }
    }

    int maxActiveOutputsPerSource = 0;
    for (auto const& [srcHostId, cnt] : activeOutputsPerSource)
    {
        (void)srcHostId;
        if (cnt > maxActiveOutputsPerSource)
        {
            maxActiveOutputsPerSource = cnt;
        }
    }

    bool const engineRunning = m_audioEngine && m_audioEngine->IsRunning();
    bool const directBypass = !engineRunning || m_audioEngine->IsDirectHardwareBypass();
    if (directBypass)
    {
        t.mode = "bypass";
    }
    else if (backend == AudioMixer::AudioEngineBackend::RustSyncV3)
    {
        t.mode = (hasAudioPod && pod.header.audio_sync_group_active != 0u) ? "sync" : "solo";
    }
    else
    {
        t.mode = (maxActiveOutputsPerSource >= 2) ? "sync" : "solo";
    }

    if (directBypass || (!m_peerState.controlConnected && activeRoutedOutputCount == 0))
    {
        t.codec = "idle";
    }
    else if (m_peerState.controlConnected && backend == AudioMixer::AudioEngineBackend::RustSyncV3)
    {
        auto const diag = m_audioEngine->GetDiagnostics();
        bool const opusActive = AudioMixer::RustAudioSyncBridge::IsBundledOpusEnabled()
            && AudioMixer::ResolveAudioOpusFallbackEnabled()
            && m_peerAudioOpusCapable
            && diag.packetLossPermille >= 20;
        t.codec = opusActive ? "opus" : "pcm16";
    }
    else if (activeRoutedOutputCount > 0)
    {
        t.codec = "pcm16";
    }
    else
    {
        t.codec = "idle";
    }

    t.secure = m_peerState.controlConnected
        && m_peerAudioSecureMediaActive
        && (backend == AudioMixer::AudioEngineBackend::RustSyncV3);
    t.clockSynced = m_peerState.controlConnected && m_peerState.clockSynchronized;
    t.clockOffsetUs = t.clockSynced ? m_peerState.clockPeerMinusLocalOffsetUs : 0;
    t.syncErrorUs = (hasAudioPod && !directBypass)
        ? pod.header.worst_audio_sync_err_us
        : 0;
    return t;
}

AppState::EngineDiagnostics AppState::GetEngineDiagnostics() const
{
    EngineDiagnostics d{};
    d.coreAbiVersion = md_core_abi_version();

    AudioMixer::AudioEngineBackend const audioBackend = m_audioEngine
        ? m_audioEngine->GetAudioEngineBackend()
        : AudioMixer::ResolveAudioEngineBackendFromEnv();
    d.audioRustV3 = (audioBackend == AudioMixer::AudioEngineBackend::RustSyncV3);

    d.kvmRustV3 = m_softKvm
        ? (m_softKvm->ActiveBackend() == MiDisplay::Synergy::KvmEngineBackend::RustCoreV3)
        : m_kvmEngineV3Enabled;

    d.transferRustV3 = m_clipSync
        ? (m_clipSync->GetTransferEngineBackend() == ClipboardAndFileSync::TransferEngineBackend::RustCoreV3)
        : (ClipboardAndFileSync::ResolveTransferEngineBackendFromEnv() == ClipboardAndFileSync::TransferEngineBackend::RustCoreV3);

    d.transferProtocolV3 = m_peerState.controlConnected
        && m_clipSync
        && (m_clipSync->NegotiatePeerTransferProtocol(ClipboardAndFileSync::kCapFilePullStream)
            == ClipboardAndFileSync::NegotiatedTransferProtocol::V3RustBlake3Lz4);

    MdCoreSnapshotPod pod{};
    bool const hasPod = m_softKvm
        && m_softKvm->SynergyBridge()
        && m_softKvm->SynergyBridge()->ReadSnapshotPod(pod);

    d.kvmPollingHz = (hasPod && pod.header.kvm_polling_rate_hz > 0u)
        ? static_cast<uint32_t>(pod.header.kvm_polling_rate_hz)
        : (m_peerState.controlConnected ? static_cast<uint32_t>((std::max)(0, KvmPollingRateHz())) : 0u);

    d.peerConnected = m_peerState.controlConnected;
    if (!m_peerState.controlConnected)
    {
        d.peerRttUs = -1;
    }
    else if (hasPod && pod.header.min_peer_rtt_us > 0)
    {
        d.peerRttUs = pod.header.min_peer_rtt_us;
    }
    else if (m_peerState.clockSynchronized && m_peerState.clockMinRttUs > 0)
    {
        d.peerRttUs = static_cast<int32_t>((std::min<int64_t>)(m_peerState.clockMinRttUs, INT32_MAX));
    }
    else if (m_peerState.activeRttMs >= 0)
    {
        d.peerRttUs = m_peerState.activeRttMs * 1000;
    }
    else
    {
        d.peerRttUs = -1;
    }
    return d;
}

void AppState::MaybePromptFirstRunSystemAuth()
{
    auto isTruthyEnvVar = [](wchar_t const* name) -> bool {
        wchar_t buf[64]{};
        DWORD len = ::GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
        if (len == 0)
        {
            return false;
        }
        if (len >= std::size(buf))
        {
            return true;
        }
        std::wstring val(buf, len);
        while (!val.empty() && (val.front() == L' ' || val.front() == L'\t')) val.erase(val.begin());
        while (!val.empty() && (val.back() == L' ' || val.back() == L'\t')) val.pop_back();
        if (val.empty() || val == L"0")
        {
            return false;
        }
        std::wstring lower = val;
        for (auto& ch : lower)
        {
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        return lower != L"false";
    };

    // CI / 自动化冒烟测试守卫：任意环境变量命中即跳过 UAC 弹窗
    if (isTruthyEnvVar(L"MIDISPLAY_SKIP_FIRST_RUN_UAC") ||
        isTruthyEnvVar(L"GITHUB_ACTIONS") ||
        isTruthyEnvVar(L"CI"))
    {
        return;
    }

    if (Config::FirstRunSystemAuthPrompted())
    {
        return;
    }

    // 立刻先落盘，防止用户拒绝 UAC 后下次启动死循环弹窗
    Config::SetFirstRunSystemAuthPrompted(true);

    if ((m_inputServiceStatus.installed && m_inputServiceStatus.running) && m_firewallAllowed)
    {
        return;
    }

    m_inputServiceBusy = true;
    m_firewallBusy = true;
    Notify();

    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    try
    {
        std::thread([weakSelf, dispatch] {
            SoftKvm::InputServiceStatus const preSvc = SoftKvm::QueryInputServiceStatus();
            bool const preFw = SoftKvm::IsFirewallRulesAllowed();
            bool ok = true;
            bool cancelled = false;
            std::wstring err;
            if (!(preSvc.installed && preSvc.running) || !preFw)
            {
                ok = SoftKvm::InstallInputServiceAndAllowFirewall(&err, &cancelled);
                if (!ok && !cancelled && !err.empty())
                {
                    MiDisplay::AppLogger::Shared().Warn(
                        "首次启动合并系统授权失败: " + Util::WideToUtf8(err),
                        MiDisplay::LogCategory::Input);
                }
            }
            SoftKvm::InputServiceStatus const queried = SoftKvm::QueryInputServiceStatus();
            bool const fwAllowed = SoftKvm::IsFirewallRulesAllowed();
            if (dispatch)
            {
                dispatch([weakSelf, ok, cancelled, queried, fwAllowed] {
                    if (auto self = weakSelf.lock())
                    {
                        if (!cancelled && ok && self->m_softKvm)
                        {
                            self->m_softKvm->RefreshInputServiceConnection();
                            auto engineStatus = self->m_softKvm->GetInputServiceStatus();
                            self->m_inputServiceStatus = engineStatus.connected ? engineStatus : queried;
                        }
                        else
                        {
                            self->m_inputServiceStatus = queried;
                        }
                        self->m_firewallAllowed = fwAllowed;
                        self->m_inputServiceBusy = false;
                        self->m_firewallBusy = false;
                        self->Notify();
                    }
                });
            }
        }).detach();
    }
    catch (...)
    {
        m_inputServiceBusy = false;
        m_firewallBusy = false;
        Notify();
    }
}

// =============================================================================
// 方案 #1：Windows 实屏红/蓝光晕物理校准与画布粗排统一闭环
// =============================================================================

void AppState::TouchCalibrationActivity() noexcept
{
    uint64_t nowMs = MonotonicNowMs();
    m_calibrationLastActivityMs = nowMs;
    m_calibrationLastActivityMsAtomic.store(nowMs, std::memory_order_release);
}

void AppState::CheckCalibrationIdleTimeout()
{
    if (!m_calibrationActive)
    {
        return;
    }
    uint64_t const nowMs = MonotonicNowMs();
    uint64_t const lastMs = std::max(
        m_calibrationLastActivityMs,
        m_calibrationLastActivityMsAtomic.load(std::memory_order_acquire));
    if (nowMs >= lastMs && (nowMs - lastMs) >= kCalibrationIdleTimeoutMs)
    {
        MiDisplay::AppLogger::Shared().Info(
            "Screen calibration idle timeout (10min), exiting safely",
            MiDisplay::LogCategory::Topology);
        AbortScreenCalibration("abort_safety", /*notifyPeer=*/true);
    }
}

bool AppState::DidPeerIntraHostOriginsChange(
    PeerProtocol::UnifiedWorkspaceLayout const& prevLayout,
    PeerProtocol::UnifiedWorkspaceLayout const& nextLayout) const
{
    if (!m_peerTopology.has_value() || m_peerTopology->hostId.empty())
    {
        return false;
    }
    std::vector<PeerLayout::OsDisplayTarget> peerTargets;
    peerTargets.reserve(m_peerTopology->displays.size());
    for (auto const& d : m_peerTopology->displays)
    {
        if (!d.isActive || d.displayKey.empty()) continue;
        PeerLayout::OsDisplayTarget t{};
        t.displayKey = d.displayKey;
        t.pnpId = d.pnpId;
        t.serialNumber = d.serialNumber;
        double const w = d.boundsW > 0.0 ? d.boundsW : static_cast<double>(std::max(1, d.pixelWidth));
        double const h = d.boundsH > 0.0 ? d.boundsH : static_cast<double>(std::max(1, d.pixelHeight));
        t.osW = std::max(1, static_cast<int>(std::llround(w)));
        t.osH = std::max(1, static_cast<int>(std::llround(h)));
        t.isPrimary = d.isPrimary;
        peerTargets.push_back(std::move(t));
    }
    if (peerTargets.size() <= 1)
    {
        return false;
    }

    auto const prevProj = PeerLayout::ProjectHostDisplaysToOsOrigins(prevLayout, m_peerTopology->hostId, peerTargets);
    auto const nextProj = PeerLayout::ProjectHostDisplaysToOsOrigins(nextLayout, m_peerTopology->hostId, peerTargets);
    if (prevProj.size() <= 1 || nextProj.size() <= 1 || prevProj.size() != nextProj.size())
    {
        return false;
    }
    for (auto const& n : nextProj)
    {
        for (auto const& p : prevProj)
        {
            if (p.displayKey == n.displayKey)
            {
                if (std::abs(n.osX - p.osX) > 1 || std::abs(n.osY - p.osY) > 1)
                {
                    return true;
                }
                break;
            }
        }
    }
    return false;
}

Calibration::OverlayScene AppState::BuildCalibrationOverlayScene(
    PeerProtocol::UnifiedWorkspaceLayout const& layout) const
{
    Calibration::OverlayScene scene{};
    scene.active = m_calibrationActive;
    scene.localHostId = m_peerConfig.localHostId;
    scene.initiatorHostId = m_calibrationInitiatorHostId;
    scene.isInitiator = m_calibrationActive
        && !m_peerConfig.localHostId.empty()
        && m_calibrationInitiatorHostId == m_peerConfig.localHostId;
    scene.initiatorGdiDeviceName = m_calibrationInitiatorGdiDeviceName;
    scene.hoveredSeamId = m_calibrationHoveredSeamId;
    scene.draggingSeamId = m_calibrationDraggingSeamId;
    scene.draggingDeltaMm = m_calibrationDraggingDeltaMm;

    if (!m_calibrationActive || m_displays.empty())
    {
        return scene;
    }

    bool const useDragCache = !m_calibrationDraggingSeamId.empty()
        && m_calibrationDragCachedLocalTopo.has_value();
    PeerProtocol::PeerHostTopology localTopoStorage{};
    PeerProtocol::PeerHostTopology const& localTopo = useDragCache
        ? *m_calibrationDragCachedLocalTopo
        : (localTopoStorage = BuildLocalPeerTopology());
    if (localTopo.activeDisplayCount <= 0)
    {
        return scene;
    }
    auto resolution = PeerLayout::ResolveAllWorkspaceSeams(layout, localTopo, m_peerTopology);
    scene.seams = resolution.seams;
    scene.CacheSeamEdges(layout);
    for (auto const& seam : resolution.seams)
    {
        if (seam.axis == PeerLayout::WorkspaceSeamAxis::Vertical)
        {
            scene.hasVerticalBlueSeam = true;
        }
        else
        {
            scene.hasHorizontalBlueSeam = true;
        }
    }

    scene.displays.reserve(m_displays.size());
    for (auto const& disp : m_displays)
    {
        if (disp.gdiDeviceName.empty()) continue;
        std::string const dispKey = Util::WideToUtf8(disp.stableKey);

        PeerProtocol::PeerDisplayDescriptor const* activeDesc = nullptr;
        for (auto const& d : localTopo.displays)
        {
            if (d.displayKey == dispKey)
            {
                if (d.isActive)
                {
                    activeDesc = &d;
                }
                break;
            }
        }
        if (!activeDesc) continue;

        Calibration::LocalDisplayCalibrationSurfaceSpec spec{};
        spec.gdiDeviceName = disp.gdiDeviceName;
        spec.displayKey = dispKey;
        spec.hostId = m_peerConfig.localHostId;
        spec.boundsPx = Calibration::ScreenRectPx{ disp.bounds.left, disp.bounds.top, disp.bounds.right, disp.bounds.bottom };
        spec.workAreaPx = Calibration::ScreenRectPx{ disp.workArea.left, disp.workArea.top, disp.workArea.right, disp.workArea.bottom };
        double cachedDpi = 0.0;
        if (useDragCache)
        {
            auto itDpi = m_calibrationDragCachedDpiByDevice.find(disp.gdiDeviceName);
            if (itDpi != m_calibrationDragCachedDpiByDevice.end() && itDpi->second > 0.1)
            {
                cachedDpi = itDpi->second;
            }
        }
        spec.dpiScale = (cachedDpi > 0.1) ? cachedDpi : QueryDpiScaleForDisplayRect(disp.bounds);
        spec.isPrimary = disp.isPrimary;
        spec.descriptor = *activeDesc;
        bool foundPlacement = false;
        for (auto const& p : layout.displays)
        {
            if (p.hostId == m_peerConfig.localHostId && p.displayKey == dispKey)
            {
                spec.placement = p;
                foundPlacement = true;
                break;
            }
        }
        if (!foundPlacement)
        {
            auto [ow, oh] = disp.EffectiveOrientedSizeMm();
            spec.placement.hostId = m_peerConfig.localHostId;
            spec.placement.hostOs = "windows";
            spec.placement.displayKey = dispKey;
            spec.placement.widthMm = ow;
            spec.placement.heightMm = oh;
            spec.placement.logicalW = static_cast<double>(std::max(1, disp.bounds.Width()));
            spec.placement.logicalH = static_cast<double>(std::max(1, disp.bounds.Height()));
            spec.placement.isPrimary = disp.isPrimary;
        }

        if (auto const* border = resolution.FindBorder(m_peerConfig.localHostId, dispKey))
        {
            spec.border = *border;
        }
        else
        {
            double const w = static_cast<double>(std::max(1, disp.bounds.Width()));
            double const h = static_cast<double>(std::max(1, disp.bounds.Height()));
            spec.border.hostId = m_peerConfig.localHostId;
            spec.border.displayKey = dispKey;
            spec.border.left = { PeerLayout::DisplayEdgeSegment{ 0.0, h, false, std::nullopt } };
            spec.border.right = { PeerLayout::DisplayEdgeSegment{ 0.0, h, false, std::nullopt } };
            spec.border.top = { PeerLayout::DisplayEdgeSegment{ 0.0, w, false, std::nullopt } };
            spec.border.bottom = { PeerLayout::DisplayEdgeSegment{ 0.0, w, false, std::nullopt } };
        }
        scene.displays.push_back(std::move(spec));
    }

    return scene;
}

void AppState::RefreshCalibrationOverlayAndKvm(
    PeerProtocol::UnifiedWorkspaceLayout const* previewLayout,
    PeerLayout::Point2D const* previewPeerDeltaMm)
{
    if (!m_calibrationActive)
    {
        if (m_calibrationOverlay)
        {
            m_calibrationOverlay->Hide();
        }
        return;
    }

    auto const& effectiveLayout = previewLayout ? *previewLayout : m_peerConfig.unifiedLayout;
    auto scene = BuildCalibrationOverlayScene(effectiveLayout);

    bool hasLastCursor = false;
    int lastCursorX = 0;
    int lastCursorY = 0;
    bool lastCursorDragging = false;
    {
        std::lock_guard<std::mutex> lk(m_calibrationCursorMutex);
        m_calibrationLocalDisplaysCache = scene.displays;
        m_calibrationPreviewPeerDeltaMm = (previewLayout && previewPeerDeltaMm)
            ? *previewPeerDeltaMm
            : PeerLayout::Point2D{ 0.0, 0.0 };
        hasLastCursor = m_hasLastCalCursorPx;
        lastCursorX = m_lastCalCursorX;
        lastCursorY = m_lastCalCursorY;
        lastCursorDragging = m_lastCalCursorDragging;
    }

    if (m_calibrationOverlay)
    {
        m_calibrationOverlay->UpdateScene(scene);
        // 拖动预览帧立即用最新 previewLayout 同帧重算本机辅助线，彻底消除跨线程旧缓存竞态
        if (previewLayout && hasLastCursor)
        {
            if (auto ptMm = Calibration::ProjectLocalCursorToPhysicalMm(scene.displays, lastCursorX, lastCursorY))
            {
                m_calibrationOverlay->UpdateCursorMm(ptMm->x, ptMm->y, /*visible=*/true, lastCursorDragging);
            }
        }
    }
    if (!previewLayout && m_softKvm)
    {
        m_softKvm->UpdateCalibrationGeometry(scene, effectiveLayout);
    }
}

void AppState::SyncSoftKvmCalibrationSession(bool preserveActiveSession)
{
    if (!m_softKvm)
    {
        return;
    }
    if (!m_calibrationActive)
    {
        m_softKvm->SetCalibrationSession(
            false,
            false,
            Calibration::OverlayScene{},
            PeerProtocol::UnifiedWorkspaceLayout{},
            preserveActiveSession);
        return;
    }

    bool const localIsDriver = !m_peerState.controlConnected
        || m_calibrationActiveDriverHostId.empty()
        || (m_calibrationActiveDriverHostId == m_peerConfig.localHostId);
    auto scene = BuildCalibrationOverlayScene(m_peerConfig.unifiedLayout);
    m_softKvm->SetCalibrationSession(true, localIsDriver, scene, m_peerConfig.unifiedLayout, false);
}

void AppState::SendCalibrationStateSyncIfConnected(bool active, std::string const& reason)
{
    if (!m_peerLink || !m_peerState.controlConnected)
    {
        return;
    }
    PeerProtocol::CalibrationStateSyncPayload pkt{};
    pkt.v = PeerProtocol::kProtocolVersion;
    pkt.calibrationId = m_calibrationId;
    pkt.active = active;
    pkt.initiatorHostId = m_calibrationInitiatorHostId;
    pkt.activeDriverHostId = m_calibrationActiveDriverHostId;
    pkt.tsMs = active ? m_calibrationTsMs : CanonicalNowMs();
    pkt.reason = reason;
    m_peerLink->SendControlJson(
        PeerProtocol::PeerMessageType::CalibrationStateSync,
        PeerProtocol::SerializeCalibrationStateSync(pkt));
}

void AppState::SetScreenCalibration(bool active)
{
    if (!active)
    {
        FinishScreenCalibration();
        return;
    }
    if (m_calibrationActive)
    {
        return;
    }
    if (m_peerConfig.localHostId.empty())
    {
        m_peerConfig.localHostId = m_hostId.empty() ? Config::GenerateId() : m_hostId;
    }

    auto localTopo = BuildLocalPeerTopology();
    if (m_peerConfig.unifiedLayout.IsEmpty() && !localTopo.displays.empty())
    {
        m_peerConfig.unifiedLayout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            std::nullopt, localTopo, m_peerTopology, CanonicalNowMs(), true, &m_peerConfig.rememberedDisplayOrigins, &m_physicalTopology);
        PeerProtocol::RecordInitialDisplayConstantsIfMissing(
            m_peerConfig.rememberedDisplayOrigins,
            m_peerConfig.unifiedLayout,
            &m_physicalTopology);
        Config::SavePeerRuntimeLayout(
            m_peerConfig.unifiedLayout,
            &m_peerConfig.rememberedDisplayOrigins,
            &m_physicalTopology);
    }

    // 双机已连接（总活跃屏 >= 2）或单机未连接但本机 >= 2 活跃屏均可进入校准
    bool const dualHostReady = m_peerState.controlConnected && m_peerConfig.unifiedLayout.displays.size() >= 2;
    bool const singleHostReady = m_displays.size() >= 2;
    if (!dualHostReady && !singleHostReady)
    {
        MiDisplay::AppLogger::Shared().Info(
            "Screen calibration skipped: fewer than 2 active displays",
            MiDisplay::LogCategory::Topology);
        return;
    }

    // 定位发起端顶部「完成」轻浮层所在屏：优先光标所在屏，回退主屏
    m_calibrationInitiatorGdiDeviceName.clear();
    if (auto curDisp = CachedDisplayAtCursor(); curDisp && !curDisp->gdiDeviceName.empty())
    {
        m_calibrationInitiatorGdiDeviceName = curDisp->gdiDeviceName;
    }
    else
    {
        for (auto const& d : m_displays)
        {
            if (d.isPrimary && !d.gdiDeviceName.empty())
            {
                m_calibrationInitiatorGdiDeviceName = d.gdiDeviceName;
                break;
            }
        }
        if (m_calibrationInitiatorGdiDeviceName.empty() && !m_displays.empty())
        {
            m_calibrationInitiatorGdiDeviceName = m_displays.front().gdiDeviceName;
        }
    }

    uint32_t nextId = ++m_calibrationSeq;
    if (nextId == 0) nextId = ++m_calibrationSeq;

    // 严格解耦 initiatorHostId（恒为本机，持有「完成」浮层与基准锚点）与 activeDriverHostId（键鼠驱动端）
    std::string peerHostId = m_peerState.peerHostId;
    if (peerHostId.empty() && m_peerTopology.has_value())
    {
        peerHostId = m_peerTopology->hostId;
    }
    if (peerHostId.empty() && m_peerConfig.trustedPeer.has_value())
    {
        peerHostId = m_peerConfig.trustedPeer->peerHostId;
    }
    std::string activeDriverHostId = m_peerConfig.localHostId;
    if (m_peerState.controlConnected && !peerHostId.empty() && m_softKvm)
    {
        SoftKvm::KvmState const curKvmState = m_softKvm->CurrentState();
        if (curKvmState == SoftKvm::KvmState::PooledLocalFocus
            || curKvmState == SoftKvm::KvmState::PooledRemoteFocus)
        {
            std::string const leaseOwner = m_softKvm->ActiveLeaseOwnerHostId();
            std::string const focusHost = m_softKvm->ActiveFocusHostId();
            if (!leaseOwner.empty())
            {
                activeDriverHostId = leaseOwner;
            }
            else if (!focusHost.empty())
            {
                activeDriverHostId = focusHost;
            }
            else
            {
                activeDriverHostId = m_peerConfig.localHostId;
            }
        }
        else
        {
            // 独立 Locked 态下由点击发起校准的本机直接担任驱动端
            activeDriverHostId = m_peerConfig.localHostId;
        }
    }

    m_calibrationActive = true;
    m_calibrationId = nextId;
    m_calibrationInitiatorHostId = m_peerConfig.localHostId;
    m_calibrationActiveDriverHostId = std::move(activeDriverHostId);
    m_calibrationTsMs = CanonicalNowMs();
    m_calibrationHasIntraHostOriginChanges = false;
    m_calibrationDragBaseLayout.reset();
    ClearCalibrationDragTopologyCache();
    CaptureCalibrationBaseline();
    m_calibrationHoveredSeamId.clear();
    m_calibrationDraggingSeamId.clear();
    m_calibrationDraggingDeltaMm = 0.0;
    {
        std::lock_guard<std::mutex> lk(m_calibrationCursorMutex);
        m_hasLastCalCursorPx = false;
        m_calibrationPreviewPeerDeltaMm = { 0.0, 0.0 };
    }

    m_calibrationIdAtomic.store(m_calibrationId, std::memory_order_release);
    m_calibrationActiveAtomic.store(true, std::memory_order_release);
    TouchCalibrationActivity();

    MiDisplay::AppLogger::Shared().Info(
        "Screen calibration started (#" + std::to_string(m_calibrationId)
            + (m_peerState.controlConnected ? ", dual-host" : ", single-host")
            + ", driver=" + m_calibrationActiveDriverHostId + ")",
        MiDisplay::LogCategory::Topology);

    SendCalibrationStateSyncIfConnected(true, "user_start");
    SyncSoftKvmContext();
    SyncSoftKvmCalibrationSession(/*preserveActiveSession=*/false);
    RefreshCalibrationOverlayAndKvm();
    SyncRustCalibrationStart();

    POINT cur{};
    if (GetCursorPos(&cur) != FALSE)
    {
        HandleCalibrationCursorMovedFromEngine(cur.x, cur.y, false);
    }
    Notify();
}

void AppState::ClearCalibrationDragTopologyCache() noexcept
{
    m_calibrationDragCachedLocalTopo.reset();
    m_calibrationDragCachedDpiByDevice.clear();
}

void AppState::CaptureCalibrationBaseline()
{
    if (!m_peerConfig.unifiedLayout.IsEmpty())
    {
        m_calibrationEntryLayout = m_peerConfig.unifiedLayout;
    }
    else
    {
        m_calibrationEntryLayout.reset();
    }

    m_calibrationEntryDisplayKeys.clear();
    m_calibrationEntryDisplayKeys.reserve(m_displays.size());
    for (auto const& d : m_displays)
    {
        if (!d.stableKey.empty())
        {
            m_calibrationEntryDisplayKeys.push_back(d.stableKey);
        }
    }
    std::sort(m_calibrationEntryDisplayKeys.begin(), m_calibrationEntryDisplayKeys.end());
}

bool AppState::IsCalibrationBaselineTopologyCurrent() const
{
    std::vector<std::wstring> currentKeys;
    currentKeys.reserve(m_displays.size());
    for (auto const& d : m_displays)
    {
        if (!d.stableKey.empty())
        {
            currentKeys.push_back(d.stableKey);
        }
    }
    std::sort(currentKeys.begin(), currentKeys.end());
    return currentKeys == m_calibrationEntryDisplayKeys;
}

void AppState::ClearCalibrationBaseline() noexcept
{
    m_calibrationEntryLayout.reset();
    m_calibrationEntryDisplayKeys.clear();
}

bool AppState::RestoreCalibrationEntryBaseline(
    std::optional<PeerProtocol::UnifiedWorkspaceLayout> const& entryLayout,
    bool topoCurrent,
    bool hadIntraHostOriginChanges,
    bool notifyPeer)
{
    if (!entryLayout.has_value())
    {
        return false;
    }
    if (!topoCurrent)
    {
        MiDisplay::AppLogger::Shared().Warn(
            "Screen calibration rollback skipped: display topology changed during session",
            MiDisplay::LogCategory::Topology);
        return false;
    }
    bool const layoutChanged = !(m_peerConfig.unifiedLayout.displays == entryLayout->displays);
    if (!layoutChanged && !hadIntraHostOriginChanges)
    {
        return false;
    }

    PeerProtocol::UnifiedWorkspaceLayout restored = *entryLayout;
    restored.v = PeerProtocol::kProtocolVersion;
    restored.updatedAtMs = (std::max)(m_peerConfig.unifiedLayout.updatedAtMs + 1, CanonicalNowMs());
    restored.updatedByHostId = LocalPeerHostId();
    restored.applyToSystem = false;

    bool const peerIntraChanged = DidPeerIntraHostOriginsChange(m_peerConfig.unifiedLayout, restored);
    m_peerConfig.unifiedLayout = std::move(restored);
    PeerProtocol::RecordAuthoritativeDisplayConstants(
        m_peerConfig.rememberedDisplayOrigins,
        m_peerConfig.unifiedLayout,
        &m_physicalTopology,
        m_peerConfig.unifiedLayout.updatedAtMs);
    SeedKnownDisplayRotationsFromCanonicalOrigins();
    Config::SavePeerAuthoritativeLayout(
        m_peerConfig.unifiedLayout,
        &m_peerConfig.rememberedDisplayOrigins,
        &m_physicalTopology);

    if (m_displays.size() > 1)
    {
        bool const saveDb = !IsLocalDesktopSandwiched();
        ApplyUnifiedLayoutToLocalSystem(
            m_peerConfig.unifiedLayout,
            /*useCcd=*/true,
            /*saveToDatabase=*/saveDb,
            kCalibrationCcdSuppressMs,
            /*forcePersist=*/hadIntraHostOriginChanges && saveDb);
    }
    if (notifyPeer)
    {
        SendPeerLayoutIfConnected(peerIntraChanged);
    }
    MiDisplay::AppLogger::Shared().Info(
        "Screen calibration rolled back to entry baseline",
        MiDisplay::LogCategory::Topology);
    return true;
}

void AppState::SyncRustCalibrationStart()
{
    if (!m_softKvm
        || m_softKvm->ActiveBackend() != MiDisplay::Synergy::KvmEngineBackend::RustCoreV3)
    {
        return;
    }
    auto* bridge = m_softKvm->SynergyBridge();
    if (!bridge || !bridge->IsInitialized())
    {
        return;
    }
    (void)bridge->DispatchIntent(
        MD_INTENT_DISPLAY_SET_CALIBRATION_ACTIVE,
        static_cast<uint32_t>(MD_INTENT_ORIGIN_LOCAL_UI),
        {},
        1,
        0);
    auto const scene = BuildCalibrationOverlayScene(m_peerConfig.unifiedLayout);
    if (scene.seams.empty())
    {
        return;
    }
    PeerProtocol::Json::Object obj;
    obj["cmd"] = "calibration";
    obj["action"] = "start";
    obj["calibration_id"] = static_cast<int64_t>(m_calibrationId);
    obj["active_driver_host_id"] = MiDisplay::Synergy::CanonicalizeHostId(m_calibrationActiveDriverHostId);
    obj["seam_id"] = scene.seams.front().seamId;
    obj["now_ms"] = CanonicalNowMs();
    std::string outJson;
    (void)bridge->DisplayCommandJson(
        PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj))),
        outJson);
}

void AppState::SyncRustCalibrationConfirm()
{
    if (!m_softKvm
        || m_softKvm->ActiveBackend() != MiDisplay::Synergy::KvmEngineBackend::RustCoreV3)
    {
        return;
    }
    auto* bridge = m_softKvm->SynergyBridge();
    if (!bridge || !bridge->IsInitialized())
    {
        return;
    }
    PeerProtocol::Json::Object obj;
    obj["cmd"] = "calibration";
    obj["action"] = "confirm";
    obj["now_ms"] = CanonicalNowMs();
    std::string outJson;
    (void)bridge->DisplayCommandJson(
        PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj))),
        outJson);
    (void)bridge->DispatchIntent(
        MD_INTENT_DISPLAY_SET_CALIBRATION_ACTIVE,
        static_cast<uint32_t>(MD_INTENT_ORIGIN_LOCAL_UI),
        {},
        0,
        0);
}

void AppState::SyncRustCalibrationCancel(std::string const& reason)
{
    if (!m_softKvm
        || m_softKvm->ActiveBackend() != MiDisplay::Synergy::KvmEngineBackend::RustCoreV3)
    {
        return;
    }
    auto* bridge = m_softKvm->SynergyBridge();
    if (!bridge || !bridge->IsInitialized())
    {
        return;
    }
    std::string const rustReason = (reason == "user_cancel" || reason == "peer_user_cancel")
        ? "user_cancel"
        : "abort_safety";
    PeerProtocol::Json::Object obj;
    obj["cmd"] = "calibration";
    obj["action"] = "cancel";
    obj["reason"] = rustReason;
    obj["now_ms"] = CanonicalNowMs();
    std::string outJson;
    (void)bridge->DisplayCommandJson(
        PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj))),
        outJson);
    (void)bridge->DispatchIntent(
        MD_INTENT_DISPLAY_SET_CALIBRATION_ACTIVE,
        static_cast<uint32_t>(MD_INTENT_ORIGIN_LOCAL_UI),
        {},
        0,
        0);
}

void AppState::HandleCalibrationEscExit()
{
    if (!m_calibrationActive)
    {
        return;
    }
    // L08: 单按 Esc 取消整轮校准，丢弃草稿并回滚至进入校准前的初始布局基线
    CancelScreenCalibration("abort_safety", /*notifyPeer=*/true);
}

void AppState::CancelScreenCalibration(std::string const& reason, bool notifyPeer)
{
    if (!m_calibrationActive)
    {
        return;
    }
    AbortScreenCalibration(
        reason.empty() ? "user_cancel" : reason,
        notifyPeer,
        /*preserveActiveSession=*/false);
}

void AppState::FinishScreenCalibration()
{
    if (!m_calibrationActive)
    {
        return;
    }

    bool const peerIntraChanged = m_calibrationEntryLayout.has_value()
        && DidPeerIntraHostOriginsChange(*m_calibrationEntryLayout, m_peerConfig.unifiedLayout);

    m_calibrationDragBaseLayout.reset();
    ClearCalibrationDragTopologyCache();
    ClearCalibrationBaseline();
    m_calibrationHoveredSeamId.clear();
    m_calibrationDraggingSeamId.clear();
    m_calibrationDraggingDeltaMm = 0.0;

    if (m_calibrationHasIntraHostOriginChanges)
    {
        bool const saveDb = !IsLocalDesktopSandwiched();
        ApplyUnifiedLayoutToLocalSystem(
            m_peerConfig.unifiedLayout,
            /*useCcd=*/true,
            /*saveToDatabase=*/saveDb,
            kCalibrationCcdSuppressMs,
            /*forcePersist=*/saveDb);
    }
    PeerProtocol::RecordAuthoritativeDisplayConstants(
        m_peerConfig.rememberedDisplayOrigins,
        m_peerConfig.unifiedLayout,
        &m_physicalTopology,
        m_peerConfig.unifiedLayout.updatedAtMs);
    SeedKnownDisplayRotationsFromCanonicalOrigins();
    Config::SavePeerAuthoritativeLayout(
        m_peerConfig.unifiedLayout,
        &m_peerConfig.rememberedDisplayOrigins,
        &m_physicalTopology);
    SendPeerLayoutIfConnected(peerIntraChanged);
    SendCalibrationStateSyncIfConnected(false, "user_commit");
    SyncRustCalibrationConfirm();

    MiDisplay::AppLogger::Shared().Info(
        "Screen calibration committed (#" + std::to_string(m_calibrationId) + ")",
        MiDisplay::LogCategory::Topology);

    m_calibrationActive = false;
    m_calibrationHasIntraHostOriginChanges = false;
    m_calibrationActiveAtomic.store(false, std::memory_order_release);
    m_calibrationIdAtomic.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(m_calibrationCursorMutex);
        m_hasLastCalCursorPx = false;
        m_calibrationPreviewPeerDeltaMm = { 0.0, 0.0 };
    }
    if (m_calibrationOverlay)
    {
        m_calibrationOverlay->Hide();
    }
    // 正常提交退出（user_commit）：若 Soft KVM 已开启，无损保留校准前的合体/独立会话状态
    SyncSoftKvmCalibrationSession(/*preserveActiveSession=*/true);
    if (m_pendingOsProjectionAfterConvergence)
    {
        ScheduleOrRunConvergedOsProjection("calibration_commit");
    }
    Notify();
}

void AppState::AbortScreenCalibration(std::string const& reason, bool notifyPeer, bool preserveActiveSession)
{
    if (!m_calibrationActive)
    {
        return;
    }

    auto entryLayout = std::move(m_calibrationEntryLayout);
    bool const topoCurrent = IsCalibrationBaselineTopologyCurrent();
    bool const hadIntraHostOriginChanges = m_calibrationHasIntraHostOriginChanges;
    uint32_t const finishedId = m_calibrationId;

    ClearCalibrationBaseline();
    m_calibrationActive = false;
    m_calibrationHasIntraHostOriginChanges = false;
    m_calibrationDragBaseLayout.reset();
    ClearCalibrationDragTopologyCache();
    m_calibrationHoveredSeamId.clear();
    m_calibrationDraggingSeamId.clear();
    m_calibrationDraggingDeltaMm = 0.0;
    m_calibrationActiveAtomic.store(false, std::memory_order_release);
    m_calibrationIdAtomic.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(m_calibrationCursorMutex);
        m_hasLastCalCursorPx = false;
        m_calibrationPreviewPeerDeltaMm = { 0.0, 0.0 };
    }

    if (m_calibrationOverlay)
    {
        m_calibrationOverlay->Hide();
    }

    // Fix 4: 必须先通过 SyncSoftKvmCalibrationSession 武装 2000ms abort-safety 冷却窗口，
    // 再调用 RestoreCalibrationEntryBaseline 触发 CCD/拓扑变更，避免 ReconcileActiveTopologyLocked 误重入！
    SyncSoftKvmCalibrationSession(preserveActiveSession);

    bool const isCommitReason = (reason == "commit" || reason == "user_commit" || reason == "peer_user_commit");
    if (!isCommitReason)
    {
        RestoreCalibrationEntryBaseline(entryLayout, topoCurrent, hadIntraHostOriginChanges, notifyPeer);
        SyncRustCalibrationCancel(reason);
    }
    else
    {
        SyncRustCalibrationConfirm();
    }

    if (notifyPeer)
    {
        SendCalibrationStateSyncIfConnected(false, reason);
    }

    MiDisplay::AppLogger::Shared().Info(
        "Screen calibration exited (#" + std::to_string(finishedId) + ", reason=" + reason + ")",
        MiDisplay::LogCategory::Topology);

    if (m_pendingOsProjectionAfterConvergence)
    {
        ScheduleOrRunConvergedOsProjection("calibration_abort");
    }
    Notify();
}

void AppState::HandleCalibrationStateSyncMessage(std::string_view json)
{
    auto pktOpt = PeerProtocol::ParseCalibrationStateSync(json);
    if (!pktOpt)
    {
        return;
    }
    auto const& pkt = *pktOpt;

    if (pkt.active)
    {
        // 0x14 重复包幂等守卫：防止并发点击或重传触发回声乒乓环路
        if (m_calibrationActive && pkt.calibrationId == m_calibrationId && pkt.initiatorHostId == m_calibrationInitiatorHostId)
        {
            return;
        }
        if (!Calibration::ShouldAcceptRemoteCalibrationStart(
                m_calibrationActive,
                m_calibrationTsMs,
                m_calibrationInitiatorHostId,
                pkt.tsMs,
                pkt.initiatorHostId))
        {
            // 本机并发发起在 (tsMs, initiatorHostId) LWW 中胜出：回推本机状态促成双端收敛
            SendCalibrationStateSyncIfConnected(true, "user_start");
            return;
        }

        auto localTopo = BuildLocalPeerTopology();
        if (m_peerConfig.unifiedLayout.IsEmpty() && !localTopo.displays.empty())
        {
            m_peerConfig.unifiedLayout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                std::nullopt, localTopo, m_peerTopology, CanonicalNowMs(), true, &m_peerConfig.rememberedDisplayOrigins, &m_physicalTopology);
            PeerProtocol::RecordInitialDisplayConstantsIfMissing(
                m_peerConfig.rememberedDisplayOrigins,
                m_peerConfig.unifiedLayout,
                &m_physicalTopology);
        }

        m_calibrationActive = true;
        m_calibrationId = pkt.calibrationId;
        m_calibrationInitiatorHostId = pkt.initiatorHostId;
        m_calibrationActiveDriverHostId = pkt.activeDriverHostId;
        m_calibrationTsMs = pkt.tsMs;
        m_calibrationHasIntraHostOriginChanges = false;
        m_calibrationDragBaseLayout.reset();
        ClearCalibrationDragTopologyCache();
        CaptureCalibrationBaseline();
        m_calibrationHoveredSeamId.clear();
        m_calibrationDraggingSeamId.clear();
        m_calibrationDraggingDeltaMm = 0.0;
        {
            std::lock_guard<std::mutex> lk(m_calibrationCursorMutex);
            m_hasLastCalCursorPx = false;
            m_calibrationPreviewPeerDeltaMm = { 0.0, 0.0 };
        }

        m_calibrationIdAtomic.store(m_calibrationId, std::memory_order_release);
        m_calibrationActiveAtomic.store(true, std::memory_order_release);
        TouchCalibrationActivity();

        MiDisplay::AppLogger::Shared().Info(
            "Screen calibration joined from peer (#" + std::to_string(m_calibrationId)
                + ", initiator=" + m_calibrationInitiatorHostId + ")",
            MiDisplay::LogCategory::Topology);

        SyncSoftKvmContext();
        SyncSoftKvmCalibrationSession(/*preserveActiveSession=*/false);
        RefreshCalibrationOverlayAndKvm();
        SyncRustCalibrationStart();
        Notify();
    }
    else
    {
        if (!m_calibrationActive)
        {
            return;
        }
        if (pkt.calibrationId != 0 && pkt.calibrationId != m_calibrationId && pkt.tsMs < m_calibrationTsMs)
        {
            return;
        }
        bool const isPeerCommit = (pkt.reason == "user_commit" || pkt.reason == "peer_user_commit");
        if (isPeerCommit)
        {
            if (m_calibrationHasIntraHostOriginChanges)
            {
                bool const saveDb = !IsLocalDesktopSandwiched();
                ApplyUnifiedLayoutToLocalSystem(
                    m_peerConfig.unifiedLayout,
                    /*useCcd=*/true,
                    /*saveToDatabase=*/saveDb,
                    kCalibrationCcdSuppressMs,
                    /*forcePersist=*/saveDb);
            }
            PeerProtocol::RecordAuthoritativeDisplayConstants(
                m_peerConfig.rememberedDisplayOrigins,
                m_peerConfig.unifiedLayout,
                &m_physicalTopology,
                m_peerConfig.unifiedLayout.updatedAtMs);
            SeedKnownDisplayRotationsFromCanonicalOrigins();
            Config::SavePeerAuthoritativeLayout(
                m_peerConfig.unifiedLayout,
                &m_peerConfig.rememberedDisplayOrigins,
                &m_physicalTopology);
        }
        AbortScreenCalibration(
            pkt.reason.empty() ? "peer_end" : pkt.reason,
            /*notifyPeer=*/false,
            /*preserveActiveSession=*/isPeerCommit);
    }
}

void AppState::HandleRemoteCalibrationCursorSync(std::vector<uint8_t> const& payload)
{
    if (!m_calibrationActiveAtomic.load(std::memory_order_acquire))
    {
        return;
    }
    auto pktOpt = PeerProtocol::DecodeCalibrationCursorSync(payload);
    if (!pktOpt)
    {
        return;
    }
    uint32_t const activeId = m_calibrationIdAtomic.load(std::memory_order_acquire);
    if (pktOpt->calibrationId != 0 && activeId != 0 && pktOpt->calibrationId != activeId)
    {
        return;
    }
    m_calibrationLastActivityMsAtomic.store(MonotonicNowMs(), std::memory_order_release);
    if (m_calibrationOverlay)
    {
        m_calibrationOverlay->UpdateCursorMm(
            static_cast<double>(pktOpt->cursorXMm),
            static_cast<double>(pktOpt->cursorYMm),
            pktOpt->visible,
            pktOpt->dragging);
    }
}

void AppState::HandleCalibrationCursorMovedFromEngine(int cursorX, int cursorY, bool dragging)
{
    if (!m_calibrationActiveAtomic.load(std::memory_order_acquire))
    {
        return;
    }
    std::optional<PeerLayout::Point2D> ptMm;
    PeerLayout::Point2D peerDeltaMm{ 0.0, 0.0 };
    {
        std::lock_guard<std::mutex> lk(m_calibrationCursorMutex);
        m_hasLastCalCursorPx = true;
        m_lastCalCursorX = cursorX;
        m_lastCalCursorY = cursorY;
        m_lastCalCursorDragging = dragging;
        ptMm = Calibration::ProjectLocalCursorToPhysicalMm(m_calibrationLocalDisplaysCache, cursorX, cursorY);
        peerDeltaMm = m_calibrationPreviewPeerDeltaMm;
    }
    if (!ptMm)
    {
        return;
    }

    uint64_t const nowMs = MonotonicNowMs();
    m_calibrationLastActivityMsAtomic.store(nowMs, std::memory_order_release);

    if (m_calibrationOverlay)
    {
        m_calibrationOverlay->UpdateCursorMm(ptMm->x, ptMm->y, /*visible=*/true, dragging);
    }

    // 60Hz（16ms 节流）投递至托盘线程发送 0x15 CalibrationCursorSync 16B 大端二进制物理毫米光标（绝不在 hookThread 同步阻塞 TCP）
    // 拖动预览期间若对端屏幕相对基线发生了 ΔpeerMm 位移，扣除 ΔpeerMm 发送，使对端在收到 0x11 前保持物理静止参照、松手 0px 跳变
    if (m_peerControlConnectedAtomic.load(std::memory_order_acquire))
    {
        uint64_t prevSent = m_lastCursorSyncSentMsAtomic.load(std::memory_order_acquire);
        if (nowMs >= prevSent && (nowMs - prevSent) >= kCalibrationCursorSyncIntervalMs)
        {
            if (m_lastCursorSyncSentMsAtomic.compare_exchange_strong(prevSent, nowMs, std::memory_order_acq_rel))
            {
                PeerProtocol::CalibrationCursorSyncPayload pkt{};
                pkt.calibrationId = m_calibrationIdAtomic.load(std::memory_order_acquire);
                pkt.visible = true;
                pkt.dragging = dragging;
                pkt.cursorXMm = static_cast<float>(ptMm->x - peerDeltaMm.x);
                pkt.cursorYMm = static_cast<float>(ptMm->y - peerDeltaMm.y);
                auto encoded = PeerProtocol::EncodeCalibrationCursorSync(pkt);
                auto weakSelf = weak_from_this();
                Post([weakSelf, encoded]() {
                    if (auto self = weakSelf.lock())
                    {
                        if (self->m_calibrationActive && self->m_peerLink && self->m_peerState.controlConnected)
                        {
                            self->m_peerLink->SendControlMessage(
                                PeerProtocol::PeerMessageType::CalibrationCursorSync,
                                encoded.data(),
                                encoded.size(),
                                0);
                        }
                    }
                });
            }
        }
    }
}

void AppState::HandleCalibrationHoverChanged(std::string const& hoveredSeamId)
{
    if (!m_calibrationActive || !m_calibrationDraggingSeamId.empty())
    {
        return;
    }
    if (m_calibrationHoveredSeamId == hoveredSeamId)
    {
        return;
    }
    m_calibrationHoveredSeamId = hoveredSeamId;
    TouchCalibrationActivity();
    RefreshCalibrationOverlayAndKvm();
}

void AppState::HandleCalibrationSeamDragUpdate(std::string const& seamId, double deltaMm)
{
    if (!m_calibrationActive || seamId.empty())
    {
        return;
    }
    TouchCalibrationActivity();
    if (!m_calibrationDragBaseLayout.has_value() || m_calibrationDraggingSeamId != seamId)
    {
        m_calibrationDragBaseLayout = m_peerConfig.unifiedLayout;
        m_calibrationDraggingSeamId = seamId;
        m_calibrationHoveredSeamId = seamId;
        m_calibrationDragCachedLocalTopo = BuildLocalPeerTopology();
        m_calibrationDragCachedDpiByDevice.clear();
        m_calibrationDragCachedDpiByDevice.reserve(m_displays.size());
        for (auto const& disp : m_displays)
        {
            if (!disp.gdiDeviceName.empty())
            {
                m_calibrationDragCachedDpiByDevice[disp.gdiDeviceName] = QueryDpiScaleForDisplayRect(disp.bounds);
            }
        }
    }
    m_calibrationDraggingDeltaMm = deltaMm;

    // 拖动中纯内存预览 + 刷新光晕与毫米读数（0 OS 调用、0 落盘、0 0x11 广播）
    auto previewLayout = PeerLayout::ApplySeamTangentDelta(
        *m_calibrationDragBaseLayout,
        seamId,
        deltaMm,
        m_calibrationInitiatorHostId);

    // 计算对端屏幕相对基线布局发生的毫米位移 ΔpeerMm，供 0x15 发送端补偿，防止松手前漂移与松手跳变
    PeerLayout::Point2D peerDeltaMm{ 0.0, 0.0 };
    auto computeDisplayDelta = [&](std::string_view hostId, std::string_view displayKey) -> std::optional<PeerLayout::Point2D> {
        PeerProtocol::UnifiedDisplayPlacement const* prevDisp = nullptr;
        PeerProtocol::UnifiedDisplayPlacement const* nextDisp = nullptr;
        for (auto const& d : m_calibrationDragBaseLayout->displays)
        {
            if (d.hostId == hostId && d.displayKey == displayKey)
            {
                prevDisp = &d;
                break;
            }
        }
        for (auto const& d : previewLayout.displays)
        {
            if (d.hostId == hostId && d.displayKey == displayKey)
            {
                nextDisp = &d;
                break;
            }
        }
        if (!prevDisp || !nextDisp)
        {
            return std::nullopt;
        }
        double const dx = nextDisp->xMm - prevDisp->xMm;
        double const dy = nextDisp->yMm - prevDisp->yMm;
        if (std::fabs(dx) > 1e-6 || std::fabs(dy) > 1e-6)
        {
            return PeerLayout::Point2D{ dx, dy };
        }
        return std::nullopt;
    };

    bool matchedSeamPeer = false;
    auto const baseSeams = PeerLayout::ResolveAllWorkspaceSeams(
        *m_calibrationDragBaseLayout, std::nullopt, std::nullopt).seams;
    for (auto const& seam : baseSeams)
    {
        if (seam.seamId != seamId) continue;
        if (seam.anchorHostId != m_peerConfig.localHostId)
        {
            if (auto d = computeDisplayDelta(seam.anchorHostId, seam.anchorDisplayKey))
            {
                peerDeltaMm = *d;
                matchedSeamPeer = true;
            }
        }
        if (!matchedSeamPeer && seam.targetHostId != m_peerConfig.localHostId)
        {
            if (auto d = computeDisplayDelta(seam.targetHostId, seam.targetDisplayKey))
            {
                peerDeltaMm = *d;
                matchedSeamPeer = true;
            }
        }
        break;
    }

    if (!matchedSeamPeer)
    {
        for (auto const& prevD : m_calibrationDragBaseLayout->displays)
        {
            if (prevD.hostId == m_peerConfig.localHostId) continue;
            if (auto d = computeDisplayDelta(prevD.hostId, prevD.displayKey))
            {
                peerDeltaMm = *d;
                break;
            }
        }
    }

    RefreshCalibrationOverlayAndKvm(&previewLayout, &peerDeltaMm);
}

void AppState::HandleCalibrationSeamDragEnd(std::string const& seamId, double finalDeltaMm)
{
    if (!m_calibrationActive)
    {
        return;
    }
    TouchCalibrationActivity();

    PeerProtocol::UnifiedWorkspaceLayout baseLayout = m_calibrationDragBaseLayout.has_value()
        ? *m_calibrationDragBaseLayout
        : m_peerConfig.unifiedLayout;
    m_calibrationDragBaseLayout.reset();
    ClearCalibrationDragTopologyCache();
    m_calibrationDraggingSeamId.clear();
    m_calibrationDraggingDeltaMm = 0.0;

    if (!seamId.empty() && std::isfinite(finalDeltaMm) && std::fabs(finalDeltaMm) > 0.05)
    {
        auto nextLayout = PeerLayout::ApplySeamTangentDelta(
            baseLayout,
            seamId,
            finalDeltaMm,
            m_calibrationInitiatorHostId);
        nextLayout.v = PeerProtocol::kProtocolVersion;
        nextLayout.updatedAtMs = CanonicalNowMs();
        nextLayout.updatedByHostId = m_peerConfig.localHostId;
        nextLayout.applyToSystem = false;

        m_peerConfig.unifiedLayout = std::move(nextLayout);
        PeerProtocol::RecordAuthoritativeDisplayConstants(
            m_peerConfig.rememberedDisplayOrigins,
            m_peerConfig.unifiedLayout,
            &m_physicalTopology,
            m_peerConfig.unifiedLayout.updatedAtMs);
        SeedKnownDisplayRotationsFromCanonicalOrigins();
        Config::SavePeerAuthoritativeLayout(
            m_peerConfig.unifiedLayout,
            &m_peerConfig.rememberedDisplayOrigins,
            &m_physicalTopology);
        // 松手分级提交：
        // - 含同机多屏原点变化：调用 CCD 会话级提交 (saveToDatabase=false) + 4000ms 防回环；
        // - 对端主机多屏投影原点变化：计算 peerIntraChanged 传入 SendPeerLayoutIfConnected(peerIntraChanged)；
        // - 仅跨机边改动：ApplyUnifiedLayoutToLocalSystem 检测到本机无差异直接跳过 (0 OS 调用)，仅发 0x11(applyToSystem=false)
        bool const peerIntraChanged = DidPeerIntraHostOriginsChange(baseLayout, m_peerConfig.unifiedLayout);
        if (ApplyUnifiedLayoutToLocalSystem(
                m_peerConfig.unifiedLayout,
                /*useCcd=*/true,
                /*saveToDatabase=*/false,
                kCalibrationCcdSuppressMs))
        {
            m_calibrationHasIntraHostOriginChanges = true;
        }
        SendPeerLayoutIfConnected(peerIntraChanged);
        SyncSoftKvmContext();
    }

    RefreshCalibrationOverlayAndKvm();
    if (m_calibrationActive && !seamId.empty() && m_peerLink && m_peerState.controlConnected)
    {
        // 有布局变化时排在 0x11 之后。零位移松手也绕过 16ms 节流，避免对端聚光停留在拖动态。
        std::optional<PeerLayout::Point2D> postCommitMm;
        {
            std::lock_guard<std::mutex> lk(m_calibrationCursorMutex);
            if (m_hasLastCalCursorPx)
            {
                postCommitMm = Calibration::ProjectLocalCursorToPhysicalMm(
                    m_calibrationLocalDisplaysCache,
                    m_lastCalCursorX,
                    m_lastCalCursorY);
            }
        }
        if (postCommitMm)
        {
            PeerProtocol::CalibrationCursorSyncPayload pkt{};
            pkt.calibrationId = m_calibrationId;
            pkt.visible = true;
            pkt.dragging = false;
            pkt.cursorXMm = static_cast<float>(postCommitMm->x);
            pkt.cursorYMm = static_cast<float>(postCommitMm->y);
            auto encoded = PeerProtocol::EncodeCalibrationCursorSync(pkt);
            m_peerLink->SendControlMessage(
                PeerProtocol::PeerMessageType::CalibrationCursorSync,
                encoded.data(),
                encoded.size(),
                0);
        }
    }
    Notify();
}

// =============================================================================
// P1: Tier 0 内屏 WMI / Tier 4 Alpha 遮罩 / 对比度 0x12 / 智能音频路由 /
//     单屏软断开 / 本地接缝重映射 / 多信任设备槽 / 脱敏兼容诊断报告
// =============================================================================

namespace
{
    DiagnosticReport::AudioOutputCategory MapAudioCategoryForReport(AudioOutputCategory cat) noexcept
    {
        switch (cat)
        {
        case AudioOutputCategory::Hdmi:
        case AudioOutputCategory::DisplayPort:
        case AudioOutputCategory::Thunderbolt:
            return DiagnosticReport::AudioOutputCategory::HdmiDp;
        case AudioOutputCategory::Bluetooth:
            return DiagnosticReport::AudioOutputCategory::Bluetooth;
        case AudioOutputCategory::BuiltIn:
            return DiagnosticReport::AudioOutputCategory::BuiltIn;
        case AudioOutputCategory::Usb:
            return DiagnosticReport::AudioOutputCategory::Usb;
        case AudioOutputCategory::Headphones:
            return DiagnosticReport::AudioOutputCategory::LineOut;
        case AudioOutputCategory::Virtual:
            return DiagnosticReport::AudioOutputCategory::Virtual;
        case AudioOutputCategory::Unknown:
        default:
            return DiagnosticReport::AudioOutputCategory::Unknown;
        }
    }

    DiagnosticReport::ControlTier MapControlTierForReport(SystemDisplay::DisplayControlTier tier) noexcept
    {
        switch (tier)
        {
        case SystemDisplay::DisplayControlTier::Tier0BuiltinWmi: return DiagnosticReport::ControlTier::Tier0;
        case SystemDisplay::DisplayControlTier::Tier1Smart: return DiagnosticReport::ControlTier::Tier1;
        case SystemDisplay::DisplayControlTier::Tier2Ddc: return DiagnosticReport::ControlTier::Tier2;
        case SystemDisplay::DisplayControlTier::Tier3SoftwareGamma: return DiagnosticReport::ControlTier::Tier3;
        case SystemDisplay::DisplayControlTier::Tier4AlphaOverlay: return DiagnosticReport::ControlTier::Tier4;
        default: return DiagnosticReport::ControlTier::Tier4;
        }
    }

    std::string QueryWindowsOsVersionUtf8()
    {
        using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll)
        {
            auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
            if (fn)
            {
                OSVERSIONINFOW vi{};
                vi.dwOSVersionInfoSize = sizeof(vi);
                if (fn(&vi) == 0)
                {
                    return std::to_string(vi.dwMajorVersion) + "."
                        + std::to_string(vi.dwMinorVersion) + "."
                        + std::to_string(vi.dwBuildNumber);
                }
            }
        }
        return "10.0";
    }

    std::string QueryCurrentUserNameUtf8()
    {
        wchar_t buf[256]{};
        DWORD len = static_cast<DWORD>(std::size(buf));
        if (GetUserNameW(buf, &len) != FALSE && len > 1)
        {
            return Util::WideToUtf8(std::wstring(buf, len - 1));
        }
        return {};
    }

    // 轻量 COM 默认音频输出设备变更通知接收器（零阻塞触发异步刷新）
    class AudioEndpointChangeClient final : public IMMNotificationClient
    {
    public:
        explicit AudioEndpointChangeClient(std::function<void()> onDefaultChanged)
            : m_onDefaultChanged(std::move(onDefaultChanged))
        {
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
        {
            if (!ppvObject) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient))
            {
                *ppvObject = static_cast<IMMNotificationClient*>(this);
                AddRef();
                return S_OK;
            }
            *ppvObject = nullptr;
            return E_NOINTERFACE;
        }

        ULONG STDMETHODCALLTYPE AddRef() override
        {
            return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
        }

        ULONG STDMETHODCALLTYPE Release() override
        {
            ULONG next = static_cast<ULONG>(m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1);
            if (next == 0)
            {
                delete this;
            }
            return next;
        }

        HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

        HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override
        {
            if (flow == eRender && (role == eConsole || role == eMultimedia) && m_onDefaultChanged)
            {
                try { m_onDefaultChanged(); }
                catch (...) {}
            }
            return S_OK;
        }

    private:
        std::atomic<long> m_refCount{ 1 };
        std::function<void()> m_onDefaultChanged;
    };

    thread_local AppState* g_seamWarpHookOwner = nullptr;
    std::atomic<bool> g_seamWarpSelfInjecting{ false };
}

void AppState::BeginContrastDrag()
{
    m_draggingContrast = true;
}

void AppState::SetContrast(int target)
{
    m_draggingContrast = false;
    auto entry = ActiveEntryShared();
    if (!entry || entry->controlTier != SystemDisplay::DisplayControlTier::Tier2Ddc
        || !entry->hasPhysicalDisplay || entry->gdiDeviceName.empty()
        || !entry->ddcContrast.supported)
    {
        return;
    }

    int const clamped = std::clamp(target, 0, 100);
    entry->ddcContrast.cachedPercent = clamped;
    entry->ddcContrast.hasValue = true;

    EnsureDdcManager();
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    uint64_t const generation = entry->connectionGeneration;
    m_ddcManager->SetContrastAsync(entry->physicalDisplayKey, entry->gdiDeviceName,
        clamped, entry->ddcContrast.maxValue,
        [weakSelf, entry, generation, clamped, dispatch](bool ok, uint8_t, uint32_t) {
            dispatch([weakSelf, entry, generation, clamped, ok] {
                auto self = weakSelf.lock();
                if (!self || entry->connectionGeneration != generation) return;
                if (ok) entry->ddcContrast.RecordWriteSuccess(clamped);
                else entry->ddcContrast.RecordWriteFailure();
            });
        });
    Notify();
}

void AppState::RefreshBuiltinBrightnessAsync()
{
    if (weak_from_this().expired())
    {
        return;
    }
    if (!m_hasBuiltinDisplay)
    {
        if (m_builtinBrightnessSupported)
        {
            m_builtinBrightnessSupported = false;
            Notify();
        }
        return;
    }
    bool expected = false;
    if (!m_builtinQueryInFlight.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
    {
        return;
    }
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    try
    {
        std::thread([weakSelf, dispatch] {
            auto reading = WmiBuiltinBrightness::Controller::Instance().QueryBrightness();
            dispatch([weakSelf, reading] {
                if (auto self = weakSelf.lock())
                {
                    self->m_builtinQueryInFlight.store(false, std::memory_order_release);
                    bool const supported = reading.has_value();
                    int const pct = reading.has_value() ? std::clamp(reading->percent, 0, 100) : self->m_builtinBrightness;
                    if (self->m_builtinBrightnessSupported != supported || self->m_builtinBrightness != pct)
                    {
                        self->m_builtinBrightnessSupported = supported;
                        self->m_builtinBrightness = pct;
                        self->Notify();
                    }
                }
            });
        }).detach();
    }
    catch (...)
    {
        m_builtinQueryInFlight.store(false, std::memory_order_release);
    }
}

void AppState::SetBuiltinBrightness(int target)
{
    if (!m_hasBuiltinDisplay) return;
    int const clamped = std::clamp(target, 0, 100);
    m_builtinBrightness = clamped;
    uint64_t const token = ++m_builtinWriteToken;
    SchedulePeerTopologyBrightnessSync();
    Notify();

    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    std::wstring const builtinGdi = m_builtinGdiDeviceName;
    try
    {
        std::thread([weakSelf, dispatch, clamped, token, builtinGdi] {
            WmiBuiltinBrightness::BuiltinBrightnessBackend used = WmiBuiltinBrightness::BuiltinBrightnessBackend::Unavailable;
            bool const ok = WmiBuiltinBrightness::Controller::Instance().SetBrightnessPercent(clamped, &used);
            dispatch([weakSelf, clamped, token, ok, used, builtinGdi] {
                if (auto self = weakSelf.lock())
                {
                    if (self->m_builtinWriteToken != token) return;
                    if (ok)
                    {
                        self->m_builtinBrightnessSupported = true;
                        if (!builtinGdi.empty())
                        {
                            AlphaDimmingOverlay::OverlayManager::Instance().Restore(builtinGdi);
                        }
                    }
                    else if (used == WmiBuiltinBrightness::BuiltinBrightnessBackend::Unavailable && !builtinGdi.empty())
                    {
                        // WMI 与 \\.\LCD 均不可用时优雅回退至 Tier 4 Alpha 遮罩调光
                        self->m_builtinBrightnessSupported = false;
                        AlphaDimmingOverlay::OverlayManager::Instance().SetBrightness(builtinGdi, clamped);
                        self->Notify();
                    }
                }
            });
        }).detach();
    }
    catch (...)
    {
    }
}

void AppState::SetForceAlphaOverlay(bool enabled)
{
    auto entry = ActiveEntryShared();
    if (!entry || entry->physicalDisplayKey.empty()) return;

    Config::SetForceAlphaOverlay(entry->physicalDisplayKey, enabled);
    if (enabled) m_forceAlphaOverlayKeys.insert(entry->physicalDisplayKey);
    else m_forceAlphaOverlayKeys.erase(entry->physicalDisplayKey);

    RecomputeEntryControlTier(*entry);
    if (!entry->gdiDeviceName.empty() && !entry->isScreenOff)
    {
        int const curBrightness = std::clamp(static_cast<int>(std::lround(entry->backlight)), 0, 100);
        if (entry->controlTier == SystemDisplay::DisplayControlTier::Tier4AlphaOverlay)
        {
            SystemDisplay::GammaBlanker::Instance().Restore(entry->gdiDeviceName);
            AlphaDimmingOverlay::OverlayManager::Instance().SetBrightness(entry->gdiDeviceName, curBrightness);
        }
        else
        {
            AlphaDimmingOverlay::OverlayManager::Instance().Restore(entry->gdiDeviceName);
        }
    }
    Notify();
}

AppState::SoftDisconnectResult AppState::SetDisplaySoftDisconnectedByKey(
    std::wstring const& stableKey,
    bool disconnect,
    bool syncTopologyActivePort,
    std::optional<int> expectedRotationDegrees,
    std::unordered_set<std::wstring> const& excludedMonitorKeys)
{
    std::wstring trimmed = Util::Trim(stableKey);
    if (trimmed.empty())
    {
        return SoftDisconnectResult::NotFound;
    }

    std::wstring targetKey = trimmed;
    std::wstring targetName;
    SystemDisplay::DisplayInfo const* activeMatch = nullptr;

    for (auto const& disp : m_displays)
    {
        if (OffHostDisconnect::Detail::DisplayKeysEqual(disp.stableKey, trimmed))
        {
            targetKey = disp.stableKey;
            targetName = !disp.friendlyName.empty() ? disp.friendlyName : disp.gdiDeviceName;
            activeMatch = &disp;
            break;
        }
    }
    if (!activeMatch)
    {
        for (auto const& k : m_manualSoftDisconnectedKeys)
        {
            if (OffHostDisconnect::Detail::DisplayKeysEqual(k, trimmed))
            {
                targetKey = k;
                if (auto it = m_manualSoftDisconnectedNames.find(k); it != m_manualSoftDisconnectedNames.end())
                {
                    targetName = it->second;
                }
                break;
            }
        }
    }
    if (targetName.empty())
    {
        for (auto const& inact : m_inactiveAvailableDisplays)
        {
            if (OffHostDisconnect::Detail::DisplayKeysEqual(inact.stableKey, targetKey))
            {
                targetKey = inact.stableKey;
                targetName = inact.friendlyName;
                break;
            }
        }
    }

    auto& ccd = SystemDisplay::CcdSoftDisconnectManager::Instance();
    bool const currentlySoftDisconnected = ccd.IsSoftDisconnected(targetKey)
        || m_manualSoftDisconnectedKeys.contains(targetKey);

    SystemDisplay::CcdOperationDiagnostics diag{};
    if (!disconnect)
    {
        std::optional<int> effectiveExpectedRotation = expectedRotationDegrees;
        std::string const localHostId = LocalPeerHostId();
        if (!effectiveExpectedRotation.has_value() && !localHostId.empty())
        {
            effectiveExpectedRotation = DisplayConvergence::LookupExpectedRotation(
                m_peerConfig.rememberedDisplayOrigins,
                localHostId,
                Util::WideToUtf8(targetKey));
        }

        auto enforceCanonicalRotationIfNeeded = [&]() {
            if (!effectiveExpectedRotation.has_value()) return;
            int const expectedRot = PeerProtocol::NormalizeRotationDegrees(*effectiveExpectedRotation);
            for (auto const& disp : m_displays)
            {
                if (!OffHostDisconnect::Detail::DisplayKeysEqual(disp.stableKey, targetKey)) continue;
                int const observedRot = PeerProtocol::NormalizeRotationDegrees(disp.rotationDegrees);
                if (observedRot != expectedRot && !disp.gdiDeviceName.empty())
                {
                    m_suppressOsLayoutCallbackUntilMs = std::max(
                        m_suppressOsLayoutCallbackUntilMs, MonotonicNowMs() + 2500ULL);
                    bool const rotOk = SystemDisplay::ApplyDisplayRotation(
                        disp.gdiDeviceName,
                        disp.stableKey,
                        expectedRot,
                        /*saveToDatabase=*/false);
                    MiDisplay::AppLogger::Shared().Info(
                        "Post-reconnect rotation enforcement " + ShortDisplayKeyUid(targetKey)
                            + " " + std::to_string(observedRot) + "->" + std::to_string(expectedRot)
                            + " ok=" + (rotOk ? "1" : "0"),
                        MiDisplay::LogCategory::Topology);
                    if (rotOk)
                    {
                        RefreshPhysicalDisplays();
                    }
                }
                break;
            }
        };

        if (activeMatch != nullptr && !currentlySoftDisconnected)
        {
            enforceCanonicalRotationIfNeeded();
            EnforceModeAndRotationCustody("soft_reconnect_already_active");
            if (syncTopologyActivePort)
            {
                SyncManualDisplayToggleToPhysicalTopology(Util::WideToUtf8(targetKey), /*enabled=*/true);
            }
            return SoftDisconnectResult::Ok;
        }

        std::unordered_set<std::wstring> effectiveExcludedKeys = excludedMonitorKeys;
        if (!m_physicalTopology.mergedGroups.empty() && !localHostId.empty())
        {
            auto const topoForExcl = BuildLocalPeerTopology();
            auto const exclPlan = DisplayConvergence::ComputeLevelTriggeredDesiredDisplays(
                m_physicalTopology,
                localHostId,
                topoForExcl,
                m_peerTopology,
                m_peerConfig.rememberedDisplayOrigins,
                CollectPendingHardwareSwitchGroupIds(),
                ConfirmedSwitchedGroupIdsForRevision(m_physicalTopology.revision));
            for (auto const& normOff : exclPlan.excludedOffHostKeys)
            {
                std::wstring offW = Util::Utf8ToWide(normOff);
                if (!OffHostDisconnect::Detail::DisplayKeysEqual(offW, targetKey))
                {
                    effectiveExcludedKeys.insert(std::move(offW));
                }
            }
        }

        ArmSwitchOsLayoutSuppression(6000ULL);
        bool const ok = ccd.EnsureTargetActive(
            targetKey,
            &diag,
            effectiveExpectedRotation,
            effectiveExcludedKeys);
        m_lastSoftReconnectAtMs = MonotonicNowMs();
        if (ok || !ccd.IsSoftDisconnected(targetKey))
        {
            for (auto it = m_manualSoftDisconnectedKeys.begin(); it != m_manualSoftDisconnectedKeys.end(); )
            {
                if (OffHostDisconnect::Detail::DisplayKeysEqual(*it, targetKey))
                {
                    m_manualSoftDisconnectedNames.erase(*it);
                    it = m_manualSoftDisconnectedKeys.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        MiDisplay::AppLogger::Shared().Info(
            "Manual SoftReconnect " + ShortDisplayKeyUid(targetKey)
                + " ok=" + (ok ? "1" : "0")
                + " branch=" + diag.branch
                + (effectiveExpectedRotation.has_value()
                    ? (" expRot=" + std::to_string(*effectiveExpectedRotation))
                    : std::string{})
                + (!effectiveExcludedKeys.empty()
                    ? (" excluded=" + std::to_string(effectiveExcludedKeys.size()))
                    : std::string{}),
            MiDisplay::LogCategory::Topology);
        RefreshPhysicalDisplays();
        enforceCanonicalRotationIfNeeded();
        if (ok && syncTopologyActivePort)
        {
            SyncManualDisplayToggleToPhysicalTopology(Util::WideToUtf8(targetKey), /*enabled=*/true);
        }
        Notify();
        return ok ? SoftDisconnectResult::Ok : SoftDisconnectResult::Failed;
    }

    // disconnect == true
    if (currentlySoftDisconnected && activeMatch == nullptr)
    {
        if (syncTopologyActivePort)
        {
            SyncManualDisplayToggleToPhysicalTopology(Util::WideToUtf8(targetKey), /*enabled=*/false);
        }
        return SoftDisconnectResult::Ok;
    }
    if (activeMatch == nullptr)
    {
        return SoftDisconnectResult::NotFound;
    }
    if (activeMatch->isBuiltin)
    {
        return SoftDisconnectResult::Protected;
    }
    // 防全黑守卫：仅单机离线（未连接对端）且仅剩最后 1 块活跃物理屏时返回保护；互联在线时静默跳过 0-path CCD 而不阻断
    if (m_displays.size() < 2u)
    {
        if (!m_peerState.controlConnected)
        {
            MiDisplay::AppLogger::Shared().Warn(
                "Manual SoftDisconnect blocked (standalone offline): at least 1 active display must remain",
                MiDisplay::LogCategory::Topology);
            return SoftDisconnectResult::Protected;
        }
        MiDisplay::AppLogger::Shared().Info(
            "Peer connected on sole active Windows display: silently skipping 0-path CCD SoftDisconnect",
            MiDisplay::LogCategory::Topology);
        if (syncTopologyActivePort)
        {
            SyncManualDisplayToggleToPhysicalTopology(Util::WideToUtf8(targetKey), /*enabled=*/false);
        }
        Notify();
        return SoftDisconnectResult::Ok;
    }

    // 软断开前缓存完整 EDID/物理尺寸元数据，确保 0x10 与 Snapshot 保留全部信息
    m_cachedDisplayMetaByKey[targetKey] = *activeMatch;
    if (targetName.empty())
    {
        targetName = L"外接显示器";
    }
    ArmSwitchOsLayoutSuppression(6000ULL);
    bool const ok = ccd.SoftDisconnect(targetKey, &diag);
    if (ok)
    {
        m_manualSoftDisconnectedKeys.insert(targetKey);
        m_manualSoftDisconnectedNames[targetKey] = targetName;
    }
    MiDisplay::AppLogger::Shared().Info(
        "Manual SoftDisconnect " + ShortDisplayKeyUid(targetKey)
            + " ok=" + (ok ? "1" : "0") + " branch=" + diag.branch,
        MiDisplay::LogCategory::Topology);
    RefreshPhysicalDisplays();
    if (ok && syncTopologyActivePort)
    {
        SyncManualDisplayToggleToPhysicalTopology(Util::WideToUtf8(targetKey), /*enabled=*/false);
    }
    Notify();
    return ok ? SoftDisconnectResult::Ok : SoftDisconnectResult::Failed;
}

bool AppState::ToggleDisplaySoftDisconnectByKey(std::wstring const& stableKey)
{
    std::wstring trimmed = Util::Trim(stableKey);
    if (trimmed.empty()) return false;
    auto& ccd = SystemDisplay::CcdSoftDisconnectManager::Instance();
    bool isOff = ccd.IsSoftDisconnected(trimmed);
    if (!isOff)
    {
        for (auto const& k : m_manualSoftDisconnectedKeys)
        {
            if (OffHostDisconnect::Detail::DisplayKeysEqual(k, trimmed))
            {
                isOff = true;
                break;
            }
        }
    }
    if (!isOff)
    {
        bool const isActive = std::any_of(
            m_displays.begin(),
            m_displays.end(),
            [&](SystemDisplay::DisplayInfo const& d) {
                return OffHostDisconnect::Detail::DisplayKeysEqual(d.stableKey, trimmed);
            });
        if (!isActive)
        {
            for (auto const& inact : m_inactiveAvailableDisplays)
            {
                if (OffHostDisconnect::Detail::DisplayKeysEqual(inact.stableKey, trimmed))
                {
                    isOff = true;
                    break;
                }
            }
        }
    }
    return SetDisplaySoftDisconnectedByKey(trimmed, !isOff) == SoftDisconnectResult::Ok;
}

void AppState::ToggleDisplaySoftDisconnect(int index)
{
    std::wstring targetKey;
    std::wstring targetName;
    if (index >= 100)
    {
        size_t const dIdx = static_cast<size_t>(index - 100);
        if (dIdx < m_displays.size())
        {
            targetKey = m_displays[dIdx].stableKey;
            targetName = m_displays[dIdx].friendlyName;
        }
    }
    else
    {
        std::shared_ptr<MonitorEntry> entry;
        if (index >= 0 && index < static_cast<int>(m_monitors.size()))
        {
            entry = m_monitors[static_cast<size_t>(index)];
        }
        else
        {
            entry = ActiveEntryShared();
        }
        if (entry)
        {
            targetKey = !entry->physicalDisplayKey.empty()
                ? entry->physicalDisplayKey
                : (!entry->pinnedDisplayKey.empty() ? entry->pinnedDisplayKey : entry->profile.linkedDisplayKey);
            targetName = EntryName(*entry);
        }
    }

    if (targetKey.empty())
    {
        // 若用户点了已手动软断开的槽位但当前无物理 key，尝试恢复最后一条手动软断开屏
        if (!m_manualSoftDisconnectedKeys.empty())
        {
            targetKey = *m_manualSoftDisconnectedKeys.begin();
        }
        else
        {
            return;
        }
    }

    if (!targetName.empty() && !m_manualSoftDisconnectedNames.contains(targetKey))
    {
        m_manualSoftDisconnectedNames[targetKey] = targetName;
    }
    ToggleDisplaySoftDisconnectByKey(targetKey);
}

PhysicalTopology::ResolvedPhysicalTopology AppState::BuildResolvedPhysicalTopology() const
{
    return BuildResolvedPhysicalTopology(BuildLocalPeerTopology());
}

PhysicalTopology::ResolvedPhysicalTopology AppState::BuildResolvedPhysicalTopology(
    PeerProtocol::PeerHostTopology const& localTopo) const
{
    std::string const localHostId = LocalPeerHostId();
    std::string const localHostName = m_peerState.localHostName.empty()
        ? Config::LocalComputerNameUtf8()
        : m_peerState.localHostName;

    std::optional<std::string> peerHostId;
    std::optional<std::string> peerHostName;
    std::string peerOs = "macos";
    if (m_peerTopology.has_value() && !m_peerTopology->hostId.empty())
    {
        peerHostId = m_peerTopology->hostId;
        peerHostName = m_peerTopology->hostName;
        peerOs = m_peerTopology->os;
    }
    else if (!m_peerState.peerHostId.empty())
    {
        peerHostId = m_peerState.peerHostId;
        peerHostName = m_peerState.peerHostName;
        peerOs = m_peerState.peerOs;
    }
    else if (m_peerConfig.trustedPeer.has_value() && m_peerConfig.trustedPeer->IsValid())
    {
        peerHostId = m_peerConfig.trustedPeer->peerHostId;
        peerHostName = m_peerConfig.trustedPeer->peerHostName;
        peerOs = m_peerConfig.trustedPeer->peerOs;
    }

    std::unordered_set<std::string> pairedSmartMonitorIds;
    std::unordered_set<std::string> pairedSmartLocalDisplayKeys;
    auto recordLocalSmartDisplayKey = [&](std::wstring const& rawW) {
        if (rawW.empty()) return;
        std::string keyUtf8 = PhysicalTopology::Detail::ToAsciiLower(
            BleProtocol::Detail::TrimAscii(Util::WideToUtf8(rawW)));
        if (!keyUtf8.empty())
        {
            pairedSmartLocalDisplayKeys.insert(std::move(keyUtf8));
        }
    };
    for (auto const& mon : m_monitors)
    {
        if (!mon || mon->isSyntheticExternal) continue;
        if (!mon->selection.primary.has_value()) continue;
        if (auto normId = BleProtocol::NormalizeDeviceId(mon->profile.bleDeviceId);
            normId.has_value() && !normId->empty())
        {
            pairedSmartMonitorIds.insert(std::move(*normId));
        }
        recordLocalSmartDisplayKey(mon->physicalDisplayKey);
        recordLocalSmartDisplayKey(mon->pinnedDisplayKey);
        recordLocalSmartDisplayKey(mon->profile.linkedDisplayKey);
    }

    return PhysicalTopology::ResolvePhysicalTopology(
        localTopo,
        m_peerTopology,
        localHostId,
        localHostName,
        peerHostId,
        peerHostName,
        peerOs,
        m_peerState.controlConnected,
        m_physicalTopology,
        "windows",
        pairedSmartMonitorIds,
        pairedSmartLocalDisplayKeys);
}

void AppState::PruneStaleUndoMergeGroupId(PhysicalTopology::ResolvedPhysicalTopology const& resolved)
{
    if (!m_lastMergedTopologyGroupId.has_value())
    {
        return;
    }
    bool const stillVisible = std::any_of(
        resolved.monitors.begin(),
        resolved.monitors.end(),
        [&](PhysicalTopology::ResolvedPhysicalMonitor const& m) {
            return m.merged && m.groupId.has_value() && *m.groupId == *m_lastMergedTopologyGroupId;
        });
    if (!stillVisible)
    {
        m_lastMergedTopologyGroupId.reset();
    }
}

bool AppState::SaveSharedDisplayNames(PeerProtocol::PhysicalTopologyConfig const& next)
{
    auto config = m_peerConfig;
    config.physicalTopology = next;
    config.unifiedLayout.physicalTopology = next;
    if (!Config::SavePeerLinkConfig(config)) return false;
    m_peerConfig = std::move(config);
    m_physicalTopology = next;
    return true;
}

bool AppState::RenameSharedDisplay(std::string const& monitorKey, std::string const& name)
{
    auto const resolved = BuildResolvedPhysicalTopology();
    PhysicalTopology::ResolvedPhysicalMonitor const* match = nullptr;
    for (auto const& monitor : resolved.monitors)
    {
        if (monitor.stableKey != monitorKey) continue;
        if (match) return false;
        match = &monitor;
    }
    if (!match) return false;
    // Do not take the geometry timestamp as the floor for an unrelated name.
    auto const now = m_peerLink ? m_peerLink->CanonicalNowMs() : CanonicalNowMs();
    auto const next = PhysicalTopology::WithSharedDisplayName(
        m_physicalTopology, *match, name, LocalPeerHostId(), now);
    if (!next) return false;
    if (*next == m_physicalTopology) return true;
    if (!SaveSharedDisplayNames(*next)) return false;
    if (m_peerLink && m_peerState.controlConnected)
    {
        auto const wire = PhysicalTopology::NamesOnlyMessage(m_physicalTopology, LocalPeerHostId());
        m_peerLink->SendControlJson(PeerProtocol::PeerMessageType::SharedLayoutSync,
                                    PeerProtocol::SerializeUnifiedWorkspaceLayout(wire));
    }
    Notify();
    return true;
}

void AppState::CommitPhysicalTopology(PeerProtocol::PhysicalTopologyConfig next, bool broadcastToPeer)
{
    auto const prevConfig = m_physicalTopology;
    m_physicalTopology = std::move(next);
    CaptureMonitorAudioTransferOnConfigChange(prevConfig, m_physicalTopology);
    if (m_lastMergedTopologyGroupId.has_value())
    {
        bool const stillInConfig = std::any_of(
            m_physicalTopology.mergedGroups.begin(),
            m_physicalTopology.mergedGroups.end(),
            [&](PeerProtocol::PhysicalMergedGroup const& g) {
                return g.groupId == *m_lastMergedTopologyGroupId;
            });
        if (!stillInConfig)
        {
            m_lastMergedTopologyGroupId.reset();
        }
    }
    if (!m_physicalTopology.IsEmpty())
    {
        m_peerConfig.physicalTopology = m_physicalTopology;
    }
    else
    {
        m_peerConfig.physicalTopology.reset();
    }

    // 同步按最新合并组 / splitPairs 重算 UnifiedWorkspaceLayout（保证空间排列去重即时生效）
    auto localTopo = BuildLocalPeerTopology();
    if (!localTopo.displays.empty() || m_peerTopology.has_value())
    {
        std::optional<PeerProtocol::UnifiedWorkspaceLayout> existingOpt =
            m_peerConfig.unifiedLayout.IsEmpty()
                ? std::nullopt
                : std::optional<PeerProtocol::UnifiedWorkspaceLayout>(m_peerConfig.unifiedLayout);
        bool const preserveExistingStamp = existingOpt.has_value() && existingOpt->updatedAtMs > 0;
        int64_t const nextTs = preserveExistingStamp ? existingOpt->updatedAtMs : CanonicalNowMs();
        std::string const preservedBy = preserveExistingStamp ? existingOpt->updatedByHostId : std::string{};
        m_peerConfig.unifiedLayout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            existingOpt,
            localTopo,
            m_peerTopology,
            nextTs,
            /*refreshLocalPositionsFromOs=*/false,
            &m_peerConfig.rememberedDisplayOrigins,
            &m_physicalTopology);
        if (preserveExistingStamp && !preservedBy.empty())
        {
            m_peerConfig.unifiedLayout.updatedByHostId = preservedBy;
        }
        m_peerConfig.unifiedLayout.applyToSystem = false;
        PeerProtocol::RecordInitialDisplayConstantsIfMissing(
            m_peerConfig.rememberedDisplayOrigins,
            m_peerConfig.unifiedLayout,
            &m_physicalTopology);
    }
    else if (!m_physicalTopology.IsEmpty())
    {
        m_peerConfig.unifiedLayout.physicalTopology = m_physicalTopology;
    }

    Config::SavePeerLinkConfig(m_peerConfig);
    SyncSoftKvmContext();
    if (broadcastToPeer)
    {
        SendPeerLayoutIfConnected(false);
    }
    ReconcilePhysicalTopologyAudio();
    SendAudioCatalogSyncToPeer();
    Notify();
}

void AppState::SyncManualDisplayToggleToPhysicalTopology(std::string const& displayKey, bool enabled)
{
    if (displayKey.empty() || m_physicalTopology.mergedGroups.empty())
    {
        return;
    }
    std::string const localHostId = LocalPeerHostId();
    if (localHostId.empty())
    {
        return;
    }
    auto const localTopo = BuildLocalPeerTopology();
    auto result = PhysicalTopology::SyncManualDisplayToggle(
        localHostId,
        displayKey,
        enabled,
        m_physicalTopology,
        localTopo,
        m_peerTopology,
        CanonicalNowMs());
    if (!result.has_value())
    {
        return;
    }
    m_lastReconciledTopologyRevision = result->config.revision;
    CommitPhysicalTopology(std::move(result->config), /*broadcastToPeer=*/true);
}

AppState::HardwareSwitchDispatchResult AppState::TryHardwareSwitchForPhysicalPort(
    std::vector<std::string> const& monitorEndpointKeys,
    std::string const& localDisplayKeyHint,
    std::string_view portKind,
    std::string_view portLabel,
    std::optional<std::string> const& targetHostId,
    bool isLocalInitiated,
    std::string const& groupIdHint)
{
    HardwareSwitchDispatchResult result{};
    std::string const localHostId = LocalPeerHostId();
    std::vector<std::wstring> localDisplayKeysW;
    std::vector<std::string> localDisplayKeysUtf8;
    std::string peerDisplayKey;
    auto pushLocalKeyW = [&](std::wstring const& keyW) {
        if (keyW.empty()) return;
        for (auto const& existing : localDisplayKeysW)
        {
            if (OffHostDisconnect::Detail::DisplayKeysEqual(existing, keyW)) return;
        }
        localDisplayKeysW.push_back(keyW);
        localDisplayKeysUtf8.push_back(Util::WideToUtf8(keyW));
    };

    if (!localDisplayKeyHint.empty())
    {
        pushLocalKeyW(Util::Utf8ToWide(localDisplayKeyHint));
    }
    for (auto const& ep : monitorEndpointKeys)
    {
        auto parsed = PhysicalTopology::ParseEndpointKey(ep);
        if (!parsed.has_value()) continue;
        if (!localHostId.empty() && parsed->first == localHostId)
        {
            pushLocalKeyW(Util::Utf8ToWide(parsed->second));
        }
        else if (peerDisplayKey.empty())
        {
            peerDisplayKey = parsed->second;
        }
    }

    auto matchesAnyLocalKey = [&](std::wstring const& candidateW) -> bool {
        if (candidateW.empty()) return false;
        for (auto const& lk : localDisplayKeysW)
        {
            if (OffHostDisconnect::Detail::DisplayKeysEqual(candidateW, lk))
            {
                return true;
            }
        }
        return false;
    };

    // 在 m_monitors 中定位关联该物理显示器的智能屏或 DDC 外接屏条目
    std::shared_ptr<MonitorEntry> matchedSmart;
    std::shared_ptr<MonitorEntry> matchedDdc;
    for (auto const& entry : m_monitors)
    {
        if (!entry) continue;
        bool const matched = matchesAnyLocalKey(entry->physicalDisplayKey)
            || matchesAnyLocalKey(entry->pinnedDisplayKey)
            || matchesAnyLocalKey(entry->profile.linkedDisplayKey);
        if (!matched) continue;
        if (entry->backendKind == SystemDisplay::DisplayBackendKind::Smart && !matchedSmart)
        {
            matchedSmart = entry;
        }
        else if (entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc && !matchedDdc)
        {
            matchedDdc = entry;
        }
    }
    if (!matchedSmart)
    {
        // 若智能屏已切走且未持久化 linkedDisplayKey，尝试通过 peerTopology/localTopology 中的 smartMonitorId 精确反查
        std::unordered_set<std::string> smartIds;
        auto collectSmartId = [&](std::optional<PeerProtocol::PeerHostTopology> const& topoOpt) {
            if (!topoOpt.has_value()) return;
            for (auto const& d : topoOpt->displays)
            {
                if (d.smartMonitorId.empty()) continue;
                std::string const epKey = PhysicalTopology::MakeEndpointKey(topoOpt->hostId, d.displayKey);
                if (std::find(monitorEndpointKeys.begin(), monitorEndpointKeys.end(), epKey) != monitorEndpointKeys.end())
                {
                    if (auto norm = BleProtocol::NormalizeDeviceId(d.smartMonitorId))
                    {
                        smartIds.insert(*norm);
                    }
                }
            }
        };
        collectSmartId(BuildLocalPeerTopology());
        collectSmartId(m_peerTopology);
        if (!smartIds.empty())
        {
            for (auto const& entry : m_monitors)
            {
                if (!entry || entry->backendKind != SystemDisplay::DisplayBackendKind::Smart) continue;
                if (auto norm = BleProtocol::NormalizeDeviceId(entry->profile.bleDeviceId);
                    norm.has_value() && smartIds.contains(*norm))
                {
                    matchedSmart = entry;
                    break;
                }
            }
        }
    }

    bool const switchingToLocal = targetHostId.has_value()
        && !localHostId.empty()
        && (*targetHostId == localHostId);

    // Tier 1：已配对/在线智能屏（BLE 或无线 ADB）
    if (matchedSmart && matchedSmart->selection.primary.has_value())
    {
        // 若收到对端 0x11 且对端自身也拥有该智能屏的在线直控通道，跳过重复硬件下发，仅执行本机 OS 软断开/恢复
        if (!isLocalInitiated && m_peerTopology.has_value())
        {
            std::unordered_set<std::string> peerClaimedSmartIds;
            for (auto const& claim : m_peerTopology->smartPortClaims)
            {
                if (auto norm = BleProtocol::NormalizeDeviceId(claim.smartMonitorId); norm && !norm->empty())
                {
                    peerClaimedSmartIds.insert(*norm);
                }
            }
            bool peerHasLocalSmart = false;
            if (auto norm = BleProtocol::NormalizeDeviceId(matchedSmart->profile.bleDeviceId);
                norm && peerClaimedSmartIds.contains(*norm))
            {
                peerHasLocalSmart = true;
            }
            else if (!peerDisplayKey.empty())
            {
                std::wstring const peerKeyW = Util::Utf8ToWide(peerDisplayKey);
                for (auto const& pd : m_peerTopology->displays)
                {
                    if (OffHostDisconnect::Detail::DisplayKeysEqual(Util::Utf8ToWide(pd.displayKey), peerKeyW))
                    {
                        if (auto normSid = BleProtocol::NormalizeDeviceId(pd.smartMonitorId);
                            normSid && peerClaimedSmartIds.contains(*normSid))
                        {
                            peerHasLocalSmart = true;
                        }
                        break;
                    }
                }
            }
            if (peerHasLocalSmart)
            {
                MiDisplay::AppLogger::Shared().Info(
                    "PhysicalTopology Tier1 Smart skipped duplicate remote switch (peer owns direct smart control) monitor="
                        + matchedSmart->profile.id,
                    MiDisplay::LogCategory::Topology);
                result.kind = HardwareSwitchDispatchKind::SwitchedLocally;
                return result;
            }
        }
        auto findLocalSmartSourceId = [&]() -> std::optional<int> {
            if (matchedSmart->lockedLocalPort.has_value())
            {
                return matchedSmart->lockedLocalPort;
            }
            if (matchedSmart->pinnedLocalPort.has_value())
            {
                return matchedSmart->pinnedLocalPort;
            }
            for (auto const& [portId, os] : matchedSmart->portHosts)
            {
                if (os == BleProtocol::ConnectedHostOS::Win)
                {
                    return portId;
                }
            }
            return std::nullopt;
        };

        std::optional<int> knownSourceForHost;
        std::optional<int> excludeLocalSourceId;
        if (switchingToLocal)
        {
            knownSourceForHost = findLocalSmartSourceId();
        }
        else
        {
            excludeLocalSourceId = findLocalSmartSourceId();
            for (auto const& [portId, os] : matchedSmart->portHosts)
            {
                if (os == BleProtocol::ConnectedHostOS::Mac)
                {
                    knownSourceForHost = portId;
                    break;
                }
            }
            if (!knownSourceForHost.has_value() && !matchedSmart->peerClaimedPorts.empty())
            {
                knownSourceForHost = *matchedSmart->peerClaimedPorts.begin();
            }
        }

        if (auto srcOpt = PhysicalTopology::ResolveSmartInputSourceId(
                portKind,
                portLabel,
                matchedSmart->supportedInputsMask,
                knownSourceForHost,
                excludeLocalSourceId))
        {
            SwitchSourceForEntry(matchedSmart, *srcOpt, /*syncPhysicalTopology=*/false);
            MiDisplay::AppLogger::Shared().Info(
                "PhysicalTopology hardware switch Tier1 Smart monitor=" + matchedSmart->profile.id
                    + " source=" + std::to_string(*srcOpt)
                    + " kind=" + std::string(portKind)
                    + " label=" + std::string(portLabel),
                MiDisplay::LogCategory::Topology);
            result.kind = HardwareSwitchDispatchKind::SwitchedLocally;
            return result;
        }
    }

    // 双向能力门控：判断本机与对端是否为白名单智能屏（未配对智能屏严禁走本地 DDC 或跨机 0x12 中继）
    bool localIsSmartMonitor = false;
    for (auto const& lk : localDisplayKeysW)
    {
        if (SystemDisplay::SmartMonitorCatalog::IsSupportedSmartMonitor(lk))
        {
            localIsSmartMonitor = true;
            break;
        }
        if (auto const* d = FindCachedDisplay(lk); d && (d->isSmartMonitor || d->IsConfigurableSmartMonitor()))
        {
            localIsSmartMonitor = true;
            break;
        }
        for (auto const& inact : m_inactiveAvailableDisplays)
        {
            if (OffHostDisconnect::Detail::DisplayKeysEqual(inact.stableKey, lk) && inact.isSmartMonitor)
            {
                localIsSmartMonitor = true;
                break;
            }
        }
        if (localIsSmartMonitor) break;
    }

    PeerProtocol::PeerDisplayDescriptor const* peerDesc = nullptr;
    if (m_peerTopology.has_value() && !peerDisplayKey.empty())
    {
        std::wstring const peerKeyW = Util::Utf8ToWide(peerDisplayKey);
        for (auto const& pd : m_peerTopology->displays)
        {
            if (OffHostDisconnect::Detail::DisplayKeysEqual(Util::Utf8ToWide(pd.displayKey), peerKeyW))
            {
                peerDesc = &pd;
                break;
            }
        }
    }
    bool const peerIsSmartMonitor = (peerDesc != nullptr && peerDesc->isSmartMonitor);
    if (localIsSmartMonitor || peerIsSmartMonitor)
    {
        MiDisplay::AppLogger::Shared().Info(
            "PhysicalTopology blocked DDC switch/relay on unpaired smart monitor kind="
                + std::string(portKind) + " label=" + std::string(portLabel),
            MiDisplay::LogCategory::Topology);
        return result;
    }

    // Tier 2a：仅在本机主动发起时执行本地 DDC/CI VCP 0x60 异步切源（收到远端 0x11 绝不抢先写 DDC，等 0x12 中继），
    // 返回 PendingLocalDdcSwitch 由 ReconcilePhysicalTopologyActivePorts 登记异步 I2C 完成回调后再门控 OS 软断开！
    if (isLocalInitiated
        && matchedDdc
        && matchedDdc->hasPhysicalDisplay
        && !matchedDdc->gdiDeviceName.empty()
        && matchedDdc->ddcInputSupported)
    {
        std::optional<DdcProtocol::DdcInputPortSpec> resolvedSpec;
        std::string const labelLower = PhysicalTopology::Detail::ToAsciiLower(
            BleProtocol::Detail::TrimAscii(portLabel));
        if (!labelLower.empty())
        {
            for (auto const& opt : matchedDdc->ddcResolvedInputs)
            {
                std::string const optLower = PhysicalTopology::Detail::ToAsciiLower(
                    BleProtocol::Detail::TrimAscii(Util::WideToUtf8(opt.label)));
                if (!optLower.empty() && optLower == labelLower)
                {
                    resolvedSpec = DdcProtocol::DdcInputPortSpec{ opt.vcpOpcode, opt.code };
                    break;
                }
            }
        }
        if (!resolvedSpec.has_value())
        {
            std::optional<uint16_t> preferredAnchored;
            std::optional<uint16_t> excludeLocalDdcCode;
            if (switchingToLocal && matchedDdc->anchoredLocalInputSpec.has_value())
            {
                preferredAnchored = matchedDdc->anchoredLocalInputSpec->value;
            }
            else if (!switchingToLocal)
            {
                if (matchedDdc->anchoredLocalInputSpec.has_value() && matchedDdc->anchoredLocalInputSpec->IsValid())
                {
                    excludeLocalDdcCode = matchedDdc->anchoredLocalInputSpec->value;
                }
                if (auto it = m_peerLearnedInputByDisplayKey.find(matchedDdc->physicalDisplayKey);
                    it != m_peerLearnedInputByDisplayKey.end())
                {
                    preferredAnchored = it->second;
                }
                if (!preferredAnchored.has_value() && peerDesc && peerDesc->anchoredVcp60 > 0)
                {
                    preferredAnchored = static_cast<uint16_t>(peerDesc->anchoredVcp60);
                }
            }
            if (auto codeOpt = PhysicalTopology::ResolveDdcInputCode(
                    portKind,
                    portLabel,
                    preferredAnchored,
                    excludeLocalDdcCode))
            {
                // 优先从本机已解析端口或本机锚定口保留自定义 VCP Opcode（如 LG 0xF4），回退标准 0x60
                if (switchingToLocal
                    && matchedDdc->anchoredLocalInputSpec.has_value()
                    && matchedDdc->anchoredLocalInputSpec->IsValid()
                    && matchedDdc->anchoredLocalInputSpec->value == *codeOpt)
                {
                    resolvedSpec = *matchedDdc->anchoredLocalInputSpec;
                }
                if (!resolvedSpec.has_value())
                {
                    for (auto const& opt : matchedDdc->ddcResolvedInputs)
                    {
                        if (opt.code == *codeOpt)
                        {
                            resolvedSpec = DdcProtocol::DdcInputPortSpec{ opt.vcpOpcode, opt.code };
                            break;
                        }
                    }
                }
                if (!resolvedSpec.has_value())
                {
                    resolvedSpec = DdcProtocol::DdcInputPortSpec::Standard(*codeOpt);
                }
            }
        }
        if (resolvedSpec.has_value() && resolvedSpec->IsValid())
        {
            result.kind = HardwareSwitchDispatchKind::PendingLocalDdcSwitch;
            result.groupId = groupIdHint;
            result.localDisplayKeysForAnchor = std::move(localDisplayKeysUtf8);
            result.targetIsLocal = switchingToLocal;
            result.requestedInputCode = (resolvedSpec->vcpOpcode == DdcProtocol::kVcpInputSource)
                ? resolvedSpec->value
                : uint16_t{ 0u };
            result.displayLabel = EntryName(*matchedDdc);
            result.localDdcEntry = matchedDdc;
            result.localDdcSpec = *resolvedSpec;
            return result;
        }
    }

    // Tier 2b：仅在本机主动发起且对端明确支持非智能屏 DDC 切源（!isSmartMonitor && supportsDdcInput）时发送 0x12，
    // 由异步 0x13 DdcRelayAck 门控后续 OS 软断开或回滚！
    if (isLocalInitiated
        && m_peerState.controlConnected
        && peerDesc != nullptr
        && !peerDesc->isSmartMonitor
        && peerDesc->supportsDdcInput)
    {
        std::string pnpId = peerDesc->pnpId;
        uint32_t serialNum = peerDesc->serialNumber;
        if (pnpId.empty())
        {
            for (auto const& lk : localDisplayKeysW)
            {
                if (auto const* d = FindCachedDisplay(lk))
                {
                    pnpId = Util::WideToUtf8(SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(d->stableKey));
                    if (serialNum == 0u) serialNum = d->edidSerialNumber;
                    break;
                }
                for (auto const& inact : m_inactiveAvailableDisplays)
                {
                    if (OffHostDisconnect::Detail::DisplayKeysEqual(inact.stableKey, lk))
                    {
                        pnpId = Util::WideToUtf8(SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(inact.stableKey));
                        if (serialNum == 0u) serialNum = inact.edidSerialNumber;
                        break;
                    }
                }
                if (!pnpId.empty()) break;
            }
        }

        std::optional<uint16_t> anchoredLocalCode;
        if (matchedDdc && matchedDdc->anchoredLocalInputSpec.has_value()
            && matchedDdc->anchoredLocalInputSpec->vcpOpcode == DdcProtocol::kVcpInputSource
            && matchedDdc->anchoredLocalInputSpec->value <= 0xFFu)
        {
            anchoredLocalCode = matchedDdc->anchoredLocalInputSpec->value;
        }
        else if (matchedDdc && matchedDdc->extPref.anchoredLocalInputCode.has_value()
            && *matchedDdc->extPref.anchoredLocalInputCode > 0u
            && *matchedDdc->extPref.anchoredLocalInputCode <= 0xFFu)
        {
            anchoredLocalCode = *matchedDdc->extPref.anchoredLocalInputCode;
        }
        else if (!localDisplayKeysW.empty())
        {
            std::wstring const edidW = SystemDisplay::SmartMonitorCatalog::ExtractEdidHardwareId(localDisplayKeysW.front());
            auto const pref = Config::LoadExternalDisplayPref(localDisplayKeysW.front(), edidW);
            if (pref.anchoredLocalInputCode.has_value()
                && *pref.anchoredLocalInputCode > 0u
                && *pref.anchoredLocalInputCode <= 0xFFu)
            {
                anchoredLocalCode = *pref.anchoredLocalInputCode;
            }
        }

        std::optional<uint16_t> preferredCode;
        std::optional<uint16_t> excludeCode;
        if (switchingToLocal)
        {
            preferredCode = anchoredLocalCode;
        }
        else
        {
            excludeCode = anchoredLocalCode;
            if (peerDesc->anchoredVcp60 > 0 && peerDesc->anchoredVcp60 <= 0xFF)
            {
                preferredCode = static_cast<uint16_t>(peerDesc->anchoredVcp60);
            }
        }

        auto const codeOpt = PhysicalTopology::ResolveDdcInputCode(portKind, portLabel, preferredCode, excludeCode);
        if (codeOpt.has_value()
            && *codeOpt > 0u
            && *codeOpt <= 0xFFu
            && (!pnpId.empty() || !peerDisplayKey.empty()))
        {
            std::string reqId;
            if (SendDdcRelayToPeer(pnpId, serialNum, peerDisplayKey, static_cast<uint8_t>(*codeOpt), &reqId))
            {
                MiDisplay::AppLogger::Shared().Info(
                    "PhysicalTopology hardware switch Tier2 DDC-Relay dispatched reqId=" + reqId
                        + " pnp=" + pnpId
                        + " peerKey=" + peerDisplayKey
                        + " code=" + std::to_string(*codeOpt)
                        + " awaiting 0x13 ACK",
                    MiDisplay::LogCategory::Topology);
                result.kind = HardwareSwitchDispatchKind::PendingPeerDdcRelay;
                result.relayRequestId = std::move(reqId);
                result.groupId = groupIdHint;
                result.localDisplayKeysForAnchor = std::move(localDisplayKeysUtf8);
                result.targetIsLocal = switchingToLocal;
                result.requestedInputCode = *codeOpt;
                result.displayLabel = Util::Utf8ToWide(peerDesc->name);
                return result;
            }
        }
    }

    MiDisplay::AppLogger::Shared().Info(
        "PhysicalTopology activate has no hardware switch channel (unpaired/ddc=0); OS soft-disconnect will be blocked"
            " kind=" + std::string(portKind)
            + " label=" + std::string(portLabel),
        MiDisplay::LogCategory::Topology);
    return result;
}

AppState::PhysicalTopologyActivateOutcome AppState::ReconcilePhysicalTopologyActivePorts(
    PeerProtocol::PhysicalTopologyConfig const& prevConfig,
    PeerProtocol::PhysicalTopologyConfig const& nextConfig,
    std::optional<std::string> const& forceGroupId,
    std::optional<std::string> const& targetStandaloneEndpointKey,
    bool isLocalInitiated,
    bool hardwareAlreadyAttempted,
    bool hardwareAlreadySwitched,
    bool isManualAttributionOnly)
{
    if (m_handoff) return PhysicalTopologyActivateOutcome::Denied;
    std::vector<PeerProtocol::PhysicalMergedGroup> targetGroups;
    if (forceGroupId.has_value() && !forceGroupId->empty())
    {
        for (auto const& g : nextConfig.mergedGroups)
        {
            if (g.groupId == *forceGroupId)
            {
                targetGroups.push_back(g);
                break;
            }
        }
    }
    else
    {
        targetGroups = PhysicalTopology::ChangedActivePortGroups(prevConfig, nextConfig);
    }

    auto const resolvedTopo = BuildResolvedPhysicalTopology();
    auto findSwitchKindForGroup = [&](std::string const& gid, std::string const& lowerLocalKey)
        -> PhysicalTopology::HardwareSwitchKind
    {
        for (auto const& mon : resolvedTopo.monitors)
        {
            bool const matchGid = !gid.empty()
                && ((mon.groupId.has_value() && *mon.groupId == gid) || mon.stableKey == ("grp:" + gid));
            bool const matchLocalKey = !lowerLocalKey.empty()
                && !mon.localDisplayKey.empty()
                && PhysicalTopology::Detail::ToAsciiLower(mon.localDisplayKey) == lowerLocalKey;
            if (matchGid || matchLocalKey)
            {
                return mon.hardwareSwitchKind;
            }
        }
        return PhysicalTopology::HardwareSwitchKind::None;
    };

    std::unordered_set<std::string> switchedGroupIds;
    std::unordered_map<std::string, HardwareSwitchDispatchResult> pendingRelaysByGroupId;
    std::unordered_map<std::string, HardwareSwitchDispatchResult> pendingLocalDdcByGroupId;
    bool hardwareSwitchedAny = hardwareAlreadySwitched;

    if (!isManualAttributionOnly && !hardwareAlreadyAttempted)
    {
        for (auto const& group : targetGroups)
        {
            if (!group.activePortId.has_value() || group.activePortId->empty()) continue;
            // 收到远端 0x11（!isLocalInitiated）时，对非 Smart 屏（Ddc / PeerDdc / None）绝不抢先执行本地 DDC 写
            if (!isLocalInitiated
                && findSwitchKindForGroup(group.groupId, "") != PhysicalTopology::HardwareSwitchKind::Smart)
            {
                continue;
            }
            for (auto const& p : group.ports)
            {
                if (p.portId == *group.activePortId)
                {
                    auto dispatchRes = TryHardwareSwitchForPhysicalPort(
                        group.endpointKeys,
                        "",
                        p.kind,
                        p.label,
                        p.hostId,
                        isLocalInitiated,
                        group.groupId);
                    if (dispatchRes.kind == HardwareSwitchDispatchKind::SwitchedLocally)
                    {
                        switchedGroupIds.insert(group.groupId);
                        hardwareSwitchedAny = true;
                    }
                    else if (dispatchRes.kind == HardwareSwitchDispatchKind::PendingPeerDdcRelay)
                    {
                        pendingRelaysByGroupId[group.groupId] = std::move(dispatchRes);
                    }
                    else if (dispatchRes.kind == HardwareSwitchDispatchKind::PendingLocalDdcSwitch)
                    {
                        pendingLocalDdcByGroupId[group.groupId] = std::move(dispatchRes);
                    }
                    break;
                }
            }
        }

        if (targetGroups.empty() && targetStandaloneEndpointKey.has_value() && !targetStandaloneEndpointKey->empty())
        {
            for (auto const& ov : nextConfig.standaloneOverrides)
            {
                if (ov.endpointKey != *targetStandaloneEndpointKey) continue;
                if (!ov.activePortId.has_value() || ov.activePortId->empty()) break;
                for (auto const& p : ov.ports)
                {
                    if (p.portId == *ov.activePortId)
                    {
                        std::string localHint;
                        if (auto parsed = PhysicalTopology::ParseEndpointKey(ov.endpointKey);
                            parsed && parsed->first == LocalPeerHostId())
                        {
                            localHint = parsed->second;
                        }
                        if (!isLocalInitiated
                            && findSwitchKindForGroup("", PhysicalTopology::Detail::ToAsciiLower(localHint))
                                != PhysicalTopology::HardwareSwitchKind::Smart)
                        {
                            break;
                        }
                        auto dispatchRes = TryHardwareSwitchForPhysicalPort(
                            { ov.endpointKey },
                            localHint,
                            p.kind,
                            p.label,
                            p.hostId,
                            isLocalInitiated,
                            ov.endpointKey);
                        if (dispatchRes.kind == HardwareSwitchDispatchKind::SwitchedLocally)
                        {
                            hardwareSwitchedAny = true;
                        }
                        else if (dispatchRes.kind == HardwareSwitchDispatchKind::PendingPeerDdcRelay)
                        {
                            pendingRelaysByGroupId[ov.endpointKey] = std::move(dispatchRes);
                        }
                        else if (dispatchRes.kind == HardwareSwitchDispatchKind::PendingLocalDdcSwitch)
                        {
                            pendingLocalDdcByGroupId[ov.endpointKey] = std::move(dispatchRes);
                        }
                        break;
                    }
                }
                break;
            }
        }
    }

    auto localTopo = BuildLocalPeerTopology();
    auto const actions = PhysicalTopology::ComputeActivePortOsActions(
        prevConfig,
        nextConfig,
        LocalPeerHostId(),
        localTopo,
        forceGroupId,
        targetStandaloneEndpointKey);

    std::unordered_map<std::string, std::string> groupIdByLowerLocalKey;
    std::string const localHostId = LocalPeerHostId();
    for (auto const& group : targetGroups)
    {
        auto recordEp = [&](std::string const& ep) {
            if (auto parsed = PhysicalTopology::ParseEndpointKey(ep); parsed && parsed->first == localHostId)
            {
                groupIdByLowerLocalKey[PhysicalTopology::Detail::ToAsciiLower(parsed->second)] = group.groupId;
            }
        };
        for (auto const& ep : group.endpointKeys) recordEp(ep);
        for (auto const& p : group.ports)
        {
            if (p.endpointKey.has_value()) recordEp(*p.endpointKey);
        }
    }

    std::unordered_set<std::string> extraDeferredGroupIds;
    for (auto const& [gid, _] : pendingRelaysByGroupId) extraDeferredGroupIds.insert(gid);
    for (auto const& [gid, _] : pendingLocalDdcByGroupId) extraDeferredGroupIds.insert(gid);

    if (m_confirmedSwitchedTopologyRevision != nextConfig.revision)
    {
        m_confirmedSwitchedTopologyRevision = nextConfig.revision;
        m_confirmedSwitchedGroupIds.clear();
    }
    for (auto const& gid : switchedGroupIds)
    {
        RecordConfirmedSwitchedGroupId(nextConfig.revision, gid);
    }
    if (hardwareAlreadySwitched)
    {
        for (auto const& group : targetGroups)
        {
            RecordConfirmedSwitchedGroupId(nextConfig.revision, group.groupId);
        }
    }

    auto const levelPlan = DisplayConvergence::ComputeLevelTriggeredDesiredDisplays(
        nextConfig,
        localHostId,
        localTopo,
        m_peerTopology,
        m_peerConfig.rememberedDisplayOrigins,
        CollectPendingHardwareSwitchGroupIds(extraDeferredGroupIds),
        ConfirmedSwitchedGroupIdsForRevision(nextConfig.revision));
    std::unordered_set<std::wstring> excludedWide;
    excludedWide.reserve(levelPlan.excludedOffHostKeys.size());
    for (auto const& normOff : levelPlan.excludedOffHostKeys)
    {
        excludedWide.insert(Util::Utf8ToWide(normOff));
    }

    if (!isManualAttributionOnly && (!targetGroups.empty() || targetStandaloneEndpointKey.has_value()))
    {
        ArmSwitchOsLayoutSuppression(6000ULL);
    }

    bool blockedByAntiHeadless = false;
    {
        // RAII 守卫：在 Step 1 重连 / RefreshPhysicalDisplays / Step 2 软断开以及 Step 3a/3b 登记未完成前，
        // 严禁嵌套 RefreshPhysicalDisplays() 提前触发 ReconcileLevelTriggeredActiveDisplays 误断尚未登记的 DDC 屏！
        struct ReconcileScopeGuard
        {
            bool& flag;
            bool prev;
            ~ReconcileScopeGuard() { flag = prev; }
        };
        bool const prevInReconcile = m_inLevelTriggeredReconcile;
        m_inLevelTriggeredReconcile = true;
        ReconcileScopeGuard reconcileGuard{ m_inLevelTriggeredReconcile, prevInReconcile };

        // 1. reconnectDisplayKeys + 电平期望上线集合（唤醒切回本机的屏幕，携带权威旋转角与异机排除集）
        std::vector<std::string> reconnectKeys;
        std::unordered_set<std::string> seenReconnectKeys;
        auto appendReconnect = [&](std::vector<std::string> const& src) {
            for (auto const& k : src)
            {
                if (k.empty()) continue;
                if (seenReconnectKeys.insert(DisplayConvergence::NormalizeKey(k)).second)
                {
                    reconnectKeys.push_back(k);
                }
            }
        };
        appendReconnect(actions.reconnectDisplayKeys);
        appendReconnect(levelPlan.desiredReconnectKeys);

        bool attemptedReconnect = false;
        for (auto const& keyUtf8 : reconnectKeys)
        {
            attemptedReconnect = true;
            std::optional<int> expRot;
            if (auto it = levelPlan.expectedRotationByKey.find(keyUtf8);
                it != levelPlan.expectedRotationByKey.end())
            {
                expRot = it->second;
            }
            else
            {
                expRot = DisplayConvergence::LookupExpectedRotation(
                    m_peerConfig.rememberedDisplayOrigins,
                    localHostId,
                    keyUtf8);
            }
            (void)SetDisplaySoftDisconnectedByKey(
                Util::Utf8ToWide(keyUtf8),
                /*disconnect=*/false,
                /*syncTopologyActivePort=*/false,
                expRot,
                excludedWide);
        }

        // 1.5 若执行过软重连，在 Step 2 软断开前重建 localTopo（确保 m_displays.size() 与反无头判定基于最新活跃集！）
        if (attemptedReconnect)
        {
            localTopo = BuildLocalPeerTopology();
        }

        // 2. disconnectDisplayKeys：绝对红线 + 异步本地 DDC/0x13 门控 + 最后 1 屏静默跳过（零报错、零回滚）
        std::unordered_map<std::string, std::vector<std::string>> deferredDisconnectKeysByGroupId;
        std::unordered_map<std::string, std::vector<std::string>> deferredLocalDdcDisconnectKeysByGroupId;
        for (auto const& keyUtf8 : actions.disconnectDisplayKeys)
        {
            std::string const lowerKey = PhysicalTopology::Detail::ToAsciiLower(keyUtf8);
            std::string gid;
            if (auto it = groupIdByLowerLocalKey.find(lowerKey); it != groupIdByLowerLocalKey.end())
            {
                gid = it->second;
            }

            // 若该物理组正在等待对端 0x13 DdcRelayAck，暂缓本机软断开，等 ACK ok==true 后补执行
            if (!gid.empty() && pendingRelaysByGroupId.contains(gid))
            {
                deferredDisconnectKeysByGroupId[gid].push_back(keyUtf8);
                continue;
            }

            // 若该物理组正在等待本机异步 DDC/CI I2C 写入完成，严禁在同调用栈同步软断开，等 onComplete(ok==true) 后补执行
            if (!gid.empty() && pendingLocalDdcByGroupId.contains(gid))
            {
                deferredLocalDdcDisconnectKeysByGroupId[gid].push_back(keyUtf8);
                continue;
            }

            bool const groupHardwareSwitched = hardwareAlreadySwitched
                || (!gid.empty() ? switchedGroupIds.contains(gid) : hardwareSwitchedAny);
            PhysicalTopology::HardwareSwitchKind const switchKind = findSwitchKindForGroup(gid, lowerKey);

            // 绝对红线：CanExecuteOsSoftDisconnectForSwitch == false（含 hardwareSwitched == false / 纯手动归属校正 / 非 Smart 远端 0x11）时 100% 跳过 OS 软断开！
            if (!PhysicalTopology::CanExecuteOsSoftDisconnectForSwitch(
                    groupHardwareSwitched,
                    isLocalInitiated,
                    switchKind,
                    isManualAttributionOnly))
            {
                if (!gid.empty())
                {
                    extraDeferredGroupIds.insert(gid);
                    // 远端 0x11 非 Smart 组命中硬守卫：武装 3.5s 有界保护窗口（覆盖发起端 3.0s 0x13 超时 + 余量），
                    // 防止对端 HPD 提前拉高导致本机在收到 0x12 DdcRelayRequest 前过早软断开本地 DDC 通道！
                    if (!isLocalInitiated && switchKind != PhysicalTopology::HardwareSwitchKind::Smart)
                    {
                        m_incomingDdcHardGuardDeadlines[gid] = MonotonicNowMs() + 3500ULL;
                    }
                }
                MiDisplay::AppLogger::Shared().Info(
                    "PhysicalTopology skipped OS soft-disconnect by hard guard (hardwareSwitched="
                        + std::string(groupHardwareSwitched ? "1" : "0")
                        + ", localInitiated=" + std::string(isLocalInitiated ? "1" : "0")
                        + ", switchKind=" + std::string(PhysicalTopology::HardwareSwitchKindToString(switchKind))
                        + ", manualOnly=" + std::string(isManualAttributionOnly ? "1" : "0") + ")",
                    MiDisplay::LogCategory::Topology);
                continue;
            }

            // 切源导致本机活跃物理屏降至 0：底层静默跳过 SoftDisconnect / SetDisplayConfig 0-path，零报错、零回滚
            PhysicalTopology::ActivePortOsActions singleDisconnect{};
            singleDisconnect.disconnectDisplayKeys.push_back(keyUtf8);
            if (m_displays.size() < 2u
                || PhysicalTopology::WillOsSoftDisconnectHitAntiHeadless(localTopo, singleDisconnect))
            {
                blockedByAntiHeadless = true;
                MiDisplay::AppLogger::Shared().Info(
                    "PhysicalTopology switch on sole active Windows display (rev="
                        + std::to_string(nextConfig.revision)
                        + "); silently skipping 0-path OS soft-disconnect without rollback",
                    MiDisplay::LogCategory::Topology);
                continue;
            }

            (void)SetDisplaySoftDisconnectedByKey(
                Util::Utf8ToWide(keyUtf8),
                /*disconnect=*/true,
                /*syncTopologyActivePort=*/false);
        }

        // 3a. 在释放 m_inLevelTriggeredReconcile 并运行 Step 2.5 前，先登记本机异步 DDC/CI 切源上下文
        if (!pendingLocalDdcByGroupId.empty())
        {
            for (auto it = m_pendingLocalDdcSwitches.begin(); it != m_pendingLocalDdcSwitches.end(); )
            {
                if (it->second.revision < nextConfig.revision)
                {
                    it = m_pendingLocalDdcSwitches.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            auto weakSelf = weak_from_this();
            for (auto& [gid, localDdc] : pendingLocalDdcByGroupId)
            {
                if (!localDdc.localDdcEntry) continue;
                uint64_t const token = ++m_localDdcSwitchSeq;
                PendingLocalDdcSwitch pending{};
                pending.token = token;
                pending.revision = nextConfig.revision;
                pending.groupId = gid;
                if (auto it = deferredLocalDdcDisconnectKeysByGroupId.find(gid);
                    it != deferredLocalDdcDisconnectKeysByGroupId.end())
                {
                    pending.localDisplayKeysToDisconnect = std::move(it->second);
                }
                pending.localDisplayKeysForAnchor = std::move(localDdc.localDisplayKeysForAnchor);
                pending.targetIsLocal = localDdc.targetIsLocal;
                pending.requestedInputCode = localDdc.requestedInputCode;
                pending.prevConfig = prevConfig;
                pending.displayLabel = std::move(localDdc.displayLabel);
                size_t const deferredCount = pending.localDisplayKeysToDisconnect.size();
                m_pendingLocalDdcSwitches[token] = std::move(pending);

                MiDisplay::AppLogger::Shared().Info(
                    "PhysicalTopology hardware switch Tier2a Local DDC dispatched token=" + std::to_string(token)
                        + " monitor=" + localDdc.localDdcEntry->profile.id
                        + " opcode=" + std::to_string(localDdc.localDdcSpec.vcpOpcode)
                        + " code=" + std::to_string(localDdc.localDdcSpec.value)
                        + " deferredDisconnects=" + std::to_string(deferredCount),
                    MiDisplay::LogCategory::Topology);
                SwitchDdcInputForEntry(
                    localDdc.localDdcEntry,
                    localDdc.localDdcSpec,
                    [weakSelf, token](bool ok, uint8_t, uint32_t) {
                        if (auto self = weakSelf.lock())
                        {
                            self->HandlePendingLocalDdcSwitchComplete(token, ok);
                        }
                    });
            }
        }

        // 3b. 登记异步 0x13 DdcRelayAck 等待上下文及 3.0s 超时回滚定时器
        for (auto& [gid, relay] : pendingRelaysByGroupId)
        {
            std::string const reqId = relay.relayRequestId;
            PendingDdcRelayContext ctx{};
            ctx.requestId = reqId;
            ctx.revision = nextConfig.revision;
            ctx.groupId = gid;
            if (auto it = deferredDisconnectKeysByGroupId.find(gid); it != deferredDisconnectKeysByGroupId.end())
            {
                ctx.localDisplayKeysToDisconnect = std::move(it->second);
            }
            ctx.localDisplayKeysForAnchor = std::move(relay.localDisplayKeysForAnchor);
            ctx.targetIsLocal = relay.targetIsLocal;
            ctx.requestedInputCode = relay.requestedInputCode;
            ctx.prevConfig = prevConfig;
            ctx.displayLabel = std::move(relay.displayLabel);
            ctx.deadlineMs = MonotonicNowMs() + 3000ULL;
            m_pendingDdcRelays[reqId] = std::move(ctx);

            auto weakSelf = weak_from_this();
            auto dispatch = m_dispatch;
            try
            {
                std::thread([weakSelf, dispatch, reqId]() {
                    std::this_thread::sleep_for(std::chrono::milliseconds(3000));
                    if (dispatch)
                    {
                        dispatch([weakSelf, reqId]() {
                            if (auto self = weakSelf.lock())
                            {
                                self->HandlePendingDdcRelayTimeout(reqId);
                            }
                        });
                    }
                }).detach();
            }
            catch (...)
            {
            }
        }
    }

    // 2.5 电平触发终局对账（在 Step 3a/3b 已全部登记且释放 m_inLevelTriggeredReconcile 后执行）：
    // 立即清退此前因 0 屏反无头而滞留的占位屏（如 UID4352）并纠正旋转，且严禁误断正在等待 DDC 的物理组
    if (!isManualAttributionOnly)
    {
        ReconcileLevelTriggeredActiveDisplays("post_topology_reconcile", extraDeferredGroupIds);
    }

    auto const decision = PhysicalTopology::EvaluateActivatePortGuardAndRollback(
        prevConfig,
        nextConfig,
        LocalPeerHostId(),
        CanonicalNowMs(),
        hardwareSwitchedAny,
        blockedByAntiHeadless,
        isLocalInitiated,
        m_lastReconciledTopologyRevision);
    m_lastReconciledTopologyRevision = decision.nextLastReconciledRevision;
    ReconcilePhysicalTopologyAudio();
    if (!isManualAttributionOnly)
    {
        m_pendingOsProjectionAfterConvergence = true;
        if (m_osProjectionPendingSinceMs == 0)
        {
            m_osProjectionPendingSinceMs = MonotonicNowMs();
        }
        ScheduleOrRunConvergedOsProjection("topology_reconcile");
    }
    return PhysicalTopologyActivateOutcome::Applied;
}

bool AppState::HandlePhysicalTopologyMerge(
    uint32_t suspectGroupId,
    std::string const& monitorKeyA,
    std::string const& monitorKeyB)
{
    auto const resolved = BuildResolvedPhysicalTopology();
    std::unordered_set<std::string> prevGroupIds;
    prevGroupIds.reserve(m_physicalTopology.mergedGroups.size());
    for (auto const& g : m_physicalTopology.mergedGroups)
    {
        prevGroupIds.insert(g.groupId);
    }
    std::optional<PeerProtocol::PhysicalTopologyConfig> next;
    if (suspectGroupId > 0u)
    {
        next = PhysicalTopology::MergeSuspectGroup(
            suspectGroupId, m_physicalTopology, resolved, LocalPeerHostId(), CanonicalNowMs());
    }
    else
    {
        next = PhysicalTopology::MergeEndpoints(
            monitorKeyA, monitorKeyB, m_physicalTopology, resolved, LocalPeerHostId(), CanonicalNowMs());
    }
    if (!next.has_value()) return false;
    std::optional<std::string> addedGroupId;
    for (auto const& g : next->mergedGroups)
    {
        if (!prevGroupIds.contains(g.groupId))
        {
            addedGroupId = g.groupId;
        }
    }
    if (!addedGroupId.has_value() && !next->mergedGroups.empty())
    {
        addedGroupId = next->mergedGroups.back().groupId;
    }
    m_lastMergedTopologyGroupId = std::move(addedGroupId);
    CommitPhysicalTopology(std::move(*next), /*broadcastToPeer=*/true);
    return true;
}

bool AppState::HandlePhysicalTopologySplit(std::string const& monitorKey)
{
    auto const resolved = BuildResolvedPhysicalTopology();
    std::optional<std::string> splitGroupId;
    for (auto const& m : resolved.monitors)
    {
        if (m.stableKey == monitorKey)
        {
            splitGroupId = m.groupId;
            break;
        }
    }
    auto next = PhysicalTopology::SplitGroup(
        monitorKey, m_physicalTopology, resolved, LocalPeerHostId(), CanonicalNowMs());
    if (!next.has_value()) return false;
    if (m_lastMergedTopologyGroupId.has_value())
    {
        bool stillPresent = false;
        for (auto const& g : next->mergedGroups)
        {
            if (g.groupId == *m_lastMergedTopologyGroupId)
            {
                stillPresent = true;
                break;
            }
        }
        if (!stillPresent || (splitGroupId.has_value() && *splitGroupId == *m_lastMergedTopologyGroupId))
        {
            m_lastMergedTopologyGroupId.reset();
        }
    }
    CommitPhysicalTopology(std::move(*next), /*broadcastToPeer=*/true);
    return true;
}

bool AppState::HandlePhysicalTopologySeparate(uint32_t suspectGroupId)
{
    auto const resolved = BuildResolvedPhysicalTopology();
    auto next = PhysicalTopology::SeparateSuspectGroup(
        suspectGroupId, m_physicalTopology, resolved, LocalPeerHostId(), CanonicalNowMs());
    if (!next.has_value()) return false;
    CommitPhysicalTopology(std::move(*next), /*broadcastToPeer=*/true);
    return true;
}

bool AppState::HandlePhysicalTopologyWire(
    std::string const& monitorKey,
    std::string const& portId,
    uint32_t targetHostUiId)
{
    auto const resolved = BuildResolvedPhysicalTopology();
    auto next = PhysicalTopology::WirePort(
        monitorKey, portId, targetHostUiId, m_physicalTopology, resolved, LocalPeerHostId(), CanonicalNowMs());
    if (!next.has_value()) return false;
    CommitPhysicalTopology(std::move(*next), /*broadcastToPeer=*/true);
    return true;
}

AppState::PhysicalTopologyActivateOutcome AppState::HandlePhysicalTopologyActivate(
    std::string const& monitorKey,
    std::string const& portId)
{
    return HandlePhysicalTopologyActivate(monitorKey, portId, 1u, nullptr);
}

AppState::PhysicalTopologyActivateOutcome AppState::HandlePhysicalTopologyActivate(
    std::string const& monitorKey,
    std::string const& portId,
    uint32_t mode,
    bool* outSwitchUnavailable)
{
    if (outSwitchUnavailable) *outSwitchUnavailable = false;
    if (mode != 1u && mode != 2u)
    {
        return PhysicalTopologyActivateOutcome::Denied;
    }
    bool const isManualAttributionOnly = (mode == 2u);

    auto const resolved = BuildResolvedPhysicalTopology();
    PhysicalTopology::ResolvedPhysicalMonitor const* targetMon = nullptr;
    PhysicalTopology::ResolvedPhysicalPort const* targetPort = nullptr;
    for (auto const& m : resolved.monitors)
    {
        if (m.stableKey == monitorKey)
        {
            targetMon = &m;
            for (auto const& p : m.ports)
            {
                if (p.portId == portId)
                {
                    targetPort = &p;
                    break;
                }
            }
            break;
        }
    }
    if (!targetMon || !targetPort)
    {
        return PhysicalTopologyActivateOutcome::Denied;
    }

    // mode == 1（硬件切源请求）但该物理屏无任何可用硬件切源通道：不修改 activePortId、不触发 OS 软断开，弹出清晰提示
    if (!isManualAttributionOnly
        && targetMon->hardwareSwitchKind == PhysicalTopology::HardwareSwitchKind::None)
    {
        std::wstring const detail = targetMon->needsSmartPairing
            ? L"需先配对智能显示器（BLE / 无线 ADB）以启用硬件切源"
            : L"显示器未开启 DDC/CI，请在显示器 OSD 开启后重试";
        NotifyUser(2u, L"无法切换输入源", detail, 1u);
        if (outSwitchUnavailable) *outSwitchUnavailable = true;
        MiDisplay::AppLogger::Shared().Info(
            "PhysicalTopology activate unavailable (mode=1, needsSmartPairing="
                + std::string(targetMon->needsSmartPairing ? "1" : "0") + ")",
            MiDisplay::LogCategory::Topology);
        return PhysicalTopologyActivateOutcome::SwitchUnavailable;
    }

    if (m_handoff) return PhysicalTopologyActivateOutcome::Denied;
    auto const prevConfig = m_physicalTopology;
    auto actOpt = PhysicalTopology::ActivatePort(
        monitorKey,
        portId,
        m_physicalTopology,
        resolved,
        LocalPeerHostId(),
        CanonicalNowMs(),
        isManualAttributionOnly);
    if (!actOpt.has_value())
    {
        return PhysicalTopologyActivateOutcome::Denied;
    }

    std::optional<std::string> forceGroupId;
    if (actOpt->materializedGroup.has_value())
    {
        forceGroupId = actOpt->materializedGroup->groupId;
    }

    // 先提交并广播 0x11 SharedLayoutSync（让对端先唤醒曾软断开的屏幕），再于 ReconcilePhysicalTopologyActivePorts 中发硬件切源 / 0x12；
    // 彻底移除提交前防全黑拒绝拦截，确保信号源切换无条件允许全部分配屏幕。
    auto const nextConfig = actOpt->config;
    m_lastReconciledTopologyRevision = nextConfig.revision;
    CommitPhysicalTopology(nextConfig, /*broadcastToPeer=*/true);
    return ReconcilePhysicalTopologyActivePorts(
        prevConfig,
        nextConfig,
        forceGroupId,
        actOpt->targetStandaloneEndpointKey,
        /*isLocalInitiated=*/true,
        /*hardwareAlreadyAttempted=*/false,
        /*hardwareAlreadySwitched=*/false,
        /*isManualAttributionOnly=*/isManualAttributionOnly);
}

bool AppState::HandlePhysicalTopologyPortLabel(
    std::string const& monitorKey,
    std::string const& portId,
    std::string const& label)
{
    auto const resolved = BuildResolvedPhysicalTopology();
    auto next = PhysicalTopology::SetPortLabel(
        monitorKey, portId, label, m_physicalTopology, resolved, LocalPeerHostId(), CanonicalNowMs());
    if (!next.has_value()) return false;
    CommitPhysicalTopology(std::move(*next), /*broadcastToPeer=*/true);
    return true;
}

bool AppState::HandlePhysicalTopologyPortAdd(std::string const& monitorKey, uint32_t kindCode)
{
    auto const resolved = BuildResolvedPhysicalTopology();
    auto next = PhysicalTopology::AddManualPort(
        monitorKey, kindCode, m_physicalTopology, resolved, LocalPeerHostId(), CanonicalNowMs());
    if (!next.has_value()) return false;
    CommitPhysicalTopology(std::move(*next), /*broadcastToPeer=*/true);
    return true;
}

bool AppState::HandlePhysicalTopologyPortRemove(std::string const& monitorKey, std::string const& portId)
{
    auto const resolved = BuildResolvedPhysicalTopology();
    auto next = PhysicalTopology::RemoveManualPort(
        monitorKey, portId, m_physicalTopology, resolved, LocalPeerHostId(), CanonicalNowMs());
    if (!next.has_value()) return false;
    CommitPhysicalTopology(std::move(*next), /*broadcastToPeer=*/true);
    return true;
}

void AppState::ReloadManualDisplaySizes()
{
    m_manualDiagonalInchesByKey = Config::LoadManualDiagonalInchesMap();
    m_forceAlphaOverlayKeys = Config::LoadForceAlphaOverlaySet();

    for (auto const& entry : m_monitors)
    {
        if (entry->isSyntheticExternal)
        {
            RecomputeEntryControlTier(*entry);
        }
    }

    // 将更新后的手动物理尺寸同步到 UnifiedWorkspaceLayout 中对应的本机屏幕，
    // 仅更新受影响本机屏在 rememberedDisplayOrigins 中的 widthMm/heightMm（绝不整表覆写对端运行期屏）
    bool layoutUpdated = false;
    int64_t const stampMs = CanonicalNowMs();
    for (auto& ud : m_peerConfig.unifiedLayout.displays)
    {
        if (ud.hostId != m_peerConfig.localHostId) continue;
        std::wstring keyW = Util::Utf8ToWide(ud.displayKey);
        if (auto const* disp = FindCachedDisplay(keyW))
        {
            auto [owMm, ohMm] = EffectiveDisplaySizeMm(*disp);
            if (std::fabs(ud.widthMm - owMm) > 0.5 || std::fabs(ud.heightMm - ohMm) > 0.5)
            {
                ud.widthMm = owMm;
                ud.heightMm = ohMm;
                layoutUpdated = true;
                std::string const origKey = PeerProtocol::MakeRememberedDisplayOriginKey(ud.hostId, ud.displayKey);
                auto it = m_peerConfig.rememberedDisplayOrigins.find(origKey);
                if (it != m_peerConfig.rememberedDisplayOrigins.end())
                {
                    it->second.widthMm = owMm;
                    it->second.heightMm = ohMm;
                    it->second.updatedAtMs = std::max(it->second.updatedAtMs, stampMs);
                }
                else if (std::isfinite(ud.xMm) && std::isfinite(ud.yMm))
                {
                    PeerProtocol::UnifiedDisplayOriginMm origin{};
                    origin.xMm = ud.xMm;
                    origin.yMm = ud.yMm;
                    origin.updatedAtMs = stampMs;
                    origin.widthMm = owMm;
                    origin.heightMm = ohMm;
                    origin.rotationDegrees = PeerProtocol::NormalizeRotationDegrees(ud.rotationDegrees);
                    m_peerConfig.rememberedDisplayOrigins[origKey] = origin;
                }
            }
        }
    }
    if (layoutUpdated)
    {
        m_peerConfig.unifiedLayout.updatedAtMs = stampMs;
        Config::SavePeerAuthoritativeLayout(
            m_peerConfig.unifiedLayout,
            &m_peerConfig.rememberedDisplayOrigins,
            &m_physicalTopology);
        SendPeerLayoutIfConnected(false);
    }

    UpdateLocalSeamWarpTopology();
    SyncLocalSeamWarpMouseHook();
    SendPeerTopologyIfConnected();
    Notify();
}

void AppState::RefreshVolumeHookCache()
{
    Hotkeys::ControlTargetMode const mode = m_hotkeyConfig.volumeTarget.mode;
    AudioVolumeRoutingMode const routing = m_audioRoutingMode;
    AudioOutputCategory const audioCat = m_activeAudioOutput.category;

    bool nonCursorSupports = false;
    if (mode != Hotkeys::ControlTargetMode::CursorScreen)
    {
        auto route = ResolveTargetMonitor(m_hotkeyConfig.volumeTarget, false);
        for (auto const& entry : route.entries)
        {
            if (CanEntryCaptureVolumeKeys(*entry))
            {
                nonCursorSupports = true;
                break;
            }
        }
    }

    std::vector<VolumeHookDisplaySlot> slots;
    slots.reserve(m_displays.size());
    for (auto const& disp : m_displays)
    {
        VolumeHookDisplaySlot slot{};
        slot.bounds = ToRect(disp.bounds);
        slot.isBuiltin = disp.isBuiltin;
        slot.supportsVolumeCapture = false;
        if (!disp.isBuiltin)
        {
            if (disp.IsConfigurableSmartMonitor())
            {
                bool matchedBound = false;
                auto it = m_displayMapping.monitorIdByDisplayKey.find(disp.stableKey);
                if (it != m_displayMapping.monitorIdByDisplayKey.end())
                {
                    for (auto const& entry : m_monitors)
                    {
                        if (!entry->isSyntheticExternal && entry->profile.id == it->second)
                        {
                            slot.supportsVolumeCapture = CanEntryCaptureVolumeKeys(*entry);
                            matchedBound = true;
                            break;
                        }
                    }
                }
                if (!matchedBound)
                {
                    for (auto const& entry : m_monitors)
                    {
                        if (entry->isSyntheticExternal && entry->physicalDisplayKey == disp.stableKey)
                        {
                            slot.supportsVolumeCapture = CanEntryCaptureVolumeKeys(*entry);
                            break;
                        }
                    }
                }
            }
            else
            {
                for (auto const& entry : m_monitors)
                {
                    if (entry->isSyntheticExternal && entry->physicalDisplayKey == disp.stableKey)
                    {
                        slot.supportsVolumeCapture = CanEntryCaptureVolumeKeys(*entry);
                        break;
                    }
                }
            }
        }
        slots.push_back(slot);
    }

    std::lock_guard<std::mutex> lock(m_volumeHookCacheMutex);
    m_hookTargetMode = mode;
    m_hookRoutingMode = routing;
    m_hookAudioCategory = audioCat;
    m_hookNonCursorSupportsVolume = nonCursorSupports;
    m_hookDisplaySlots = std::move(slots);
}

AppState::VolumeHookEvalResult AppState::EvaluateVolumeCaptureAtPoint(POINT cursorPt) const noexcept
{
    VolumeHookEvalResult res{};
    if (m_softKvm && m_softKvm->CurrentState() == SoftKvm::KvmState::PooledRemoteFocus)
    {
        // 光标在远端主机时统一交由 SoftKvm 依据真实 heldMods 裁决（避免 GetAsyncKeyState 漏判已吞修饰键）
        res.deferToSoftKvm = true;
        return res;
    }
    if (m_audioEngine && m_audioEngine->IsRunning())
    {
        // Phase 5 统一全局音量键：直接由混合器统一作用于第 3 栏激活发声设备（Alt+音量键仍由 VolumeKeyPolicy 透传）
        res.routingMode = AudioVolumeRoutingMode::AlwaysControlCursorMonitor;
        res.activeAudioCategory = AudioOutputCategory::Unknown;
        res.cursorOnExternalMonitor = true;
        res.monitorSupportsVolume = true;
        return res;
    }
    std::lock_guard<std::mutex> lock(m_volumeHookCacheMutex);
    res.routingMode = m_hookRoutingMode;
    res.activeAudioCategory = m_hookAudioCategory;

    if (m_hookTargetMode != Hotkeys::ControlTargetMode::CursorScreen)
    {
        res.cursorOnExternalMonitor = true;
        res.monitorSupportsVolume = m_hookNonCursorSupportsVolume;
        return res;
    }

    for (auto const& slot : m_hookDisplaySlots)
    {
        if (cursorPt.x >= slot.bounds.left && cursorPt.x < slot.bounds.right
            && cursorPt.y >= slot.bounds.top && cursorPt.y < slot.bounds.bottom)
        {
            res.cursorOnExternalMonitor = !slot.isBuiltin;
            res.monitorSupportsVolume = !slot.isBuiltin && slot.supportsVolumeCapture;
            return res;
        }
    }

    // 拓扑为空或光标未命中任何已知矩形时保守放行给系统
    res.cursorOnExternalMonitor = false;
    res.monitorSupportsVolume = false;
    return res;
}

void AppState::RefreshAudioOutputAsync()
{
    if (weak_from_this().expired())
    {
        return;
    }
    bool expected = false;
    if (!m_audioQueryInFlight.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
    {
        return;
    }
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    try
    {
        std::thread([weakSelf, dispatch] {
            AudioOutputEndpointInfo info = AudioOutputMonitor::QueryDefaultOutput();
            dispatch([weakSelf, info = std::move(info)]() mutable {
                if (auto self = weakSelf.lock())
                {
                    self->m_audioQueryInFlight.store(false, std::memory_order_release);
                    bool const changed = (self->m_activeAudioOutput.category != info.category
                        || self->m_activeAudioOutput.friendlyName != info.friendlyName);
                    self->m_activeAudioOutput = std::move(info);
                    self->RefreshVolumeHookCache();
                    if (changed)
                    {
                        self->Notify();
                    }
                }
            });
        }).detach();
    }
    catch (...)
    {
        m_audioQueryInFlight.store(false, std::memory_order_release);
    }
}

void AppState::SetAudioRoutingMode(AudioVolumeRoutingMode mode)
{
    m_audioRoutingMode = mode;
    Config::SetAudioVolumeRoutingMode(mode);
    RefreshVolumeHookCache();
    Notify();
}

void AppState::StartAudioOutputNotificationWatcher()
{
    if (m_audioWatcherThread.joinable()) return;
    auto weakSelf = weak_from_this();
    if (weakSelf.expired()) return;
    auto dispatch = m_dispatch;
    m_audioWatcherStopRequested.store(false, std::memory_order_release);
    std::promise<void> ready;
    auto readyFuture = ready.get_future();
    try
    {
        m_audioWatcherThread = std::thread([this, weakSelf, dispatch, ready = std::move(ready)]() mutable {
            MSG msg{};
            PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
            m_audioWatcherThreadId.store(GetCurrentThreadId(), std::memory_order_release);
            ready.set_value();

            HRESULT const hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            bool const shouldUninit = (hrInit == S_OK || hrInit == S_FALSE);
            IMMDeviceEnumerator* enumerator = nullptr;
            AudioEndpointChangeClient* client = nullptr;
            bool registered = false;

            if (!m_audioWatcherStopRequested.load(std::memory_order_acquire)
                && (SUCCEEDED(hrInit) || hrInit == RPC_E_CHANGED_MODE))
            {
                HRESULT hr = CoCreateInstance(
                    __uuidof(MMDeviceEnumerator),
                    nullptr,
                    CLSCTX_ALL,
                    __uuidof(IMMDeviceEnumerator),
                    reinterpret_cast<void**>(&enumerator));
                if (SUCCEEDED(hr) && enumerator)
                {
                    client = new AudioEndpointChangeClient([weakSelf, dispatch]() {
                        dispatch([weakSelf]() {
                            if (auto self = weakSelf.lock())
                            {
                                self->RefreshAudioOutputAsync();
                            }
                        });
                    });
                    if (SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(client)))
                    {
                        registered = true;
                    }
                }
            }

            if (!m_audioWatcherStopRequested.load(std::memory_order_acquire))
            {
                while (GetMessageW(&msg, nullptr, 0, 0) > 0)
                {
                    if (m_audioWatcherStopRequested.load(std::memory_order_acquire)) break;
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }

            if (enumerator)
            {
                if (registered && client)
                {
                    enumerator->UnregisterEndpointNotificationCallback(client);
                }
                enumerator->Release();
            }
            if (client)
            {
                client->Release();
            }
            if (shouldUninit)
            {
                CoUninitialize();
            }
            m_audioWatcherThreadId.store(0, std::memory_order_release);
        });
        readyFuture.wait();
    }
    catch (...)
    {
    }
}

void AppState::StopAudioOutputNotificationWatcher()
{
    m_audioWatcherStopRequested.store(true, std::memory_order_release);
    DWORD const tid = m_audioWatcherThreadId.load(std::memory_order_acquire);
    if (tid != 0)
    {
        PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    if (m_audioWatcherThread.joinable())
    {
        m_audioWatcherThread.join();
    }
}

void AppState::UpdateLocalSeamWarpTopology()
{
    auto const localTopo = BuildLocalPeerTopology();
    PeerProtocol::UnifiedWorkspaceLayout effectiveLayout = m_peerConfig.unifiedLayout;
    if (effectiveLayout.IsEmpty() && !m_displays.empty())
    {
        effectiveLayout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            std::nullopt, localTopo, m_peerTopology, 0, true, &m_peerConfig.rememberedDisplayOrigins, &m_physicalTopology);
    }

    bool recommended = false;
    {
        std::lock_guard<std::mutex> lock(m_localSeamWarpMutex);
        m_localSeamWarp.SetEnabled(m_localSeamWarpEnabled);
        m_localSeamWarp.UpdateLayout(effectiveLayout, localTopo);
        recommended = LocalSeamWarp::ShouldRecommendLocalSeamWarp(m_localSeamWarp.Displays(), localTopo.hostId);
        if (!recommended)
        {
            recommended = LocalSeamWarp::ShouldRecommendLocalSeamWarp(localTopo.displays);
        }
    }
    m_localSeamWarpRecommended = recommended;
}

void AppState::SetLocalSeamWarpEnabled(bool enabled)
{
    m_localSeamWarpEnabled = enabled;
    Config::SetLocalSeamWarpEnabled(enabled);
    {
        std::lock_guard<std::mutex> lock(m_localSeamWarpMutex);
        m_localSeamWarp.SetEnabled(enabled);
        if (!enabled) m_localSeamWarp.ResetTracking();
    }
    UpdateLocalSeamWarpTopology();
    SyncLocalSeamWarpMouseHook();
    Notify();
}

void AppState::SyncLocalSeamWarpMouseHook()
{
    bool hasSeams = false;
    {
        std::lock_guard<std::mutex> lock(m_localSeamWarpMutex);
        hasSeams = !m_localSeamWarp.IntraHostSeams().empty();
    }
    bool const shouldRun = m_localSeamWarpEnabled && hasSeams && !m_shutdownPrepared;
    if (!shouldRun)
    {
        StopLocalSeamWarpMouseHook();
        return;
    }
    if (m_seamWarpMouseThread.joinable()) return;

    m_seamWarpStopRequested.store(false, std::memory_order_release);
    std::promise<void> ready;
    auto readyFuture = ready.get_future();
    try
    {
        m_seamWarpHookRunning.store(true, std::memory_order_release);
        m_seamWarpMouseThread = std::thread([this, ready = std::move(ready)]() mutable {
            MSG msg{};
            PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
            m_seamWarpMouseThreadId.store(GetCurrentThreadId(), std::memory_order_release);
            g_seamWarpHookOwner = this;
            ready.set_value();

            auto hookProc = [](int code, WPARAM wParam, LPARAM lParam) -> LRESULT {
                if (code == HC_ACTION && wParam == WM_MOUSEMOVE && g_seamWarpHookOwner != nullptr
                    && !g_seamWarpSelfInjecting.load(std::memory_order_acquire))
                {
                    auto const* ms = reinterpret_cast<MSLLHOOKSTRUCT const*>(lParam);
                    if (ms && (ms->flags & LLMHF_INJECTED) == 0
                        && ms->dwExtraInfo != static_cast<ULONG_PTR>(SoftKvm::kSelfInjectedExtraInfo))
                    {
                        AppState* self = g_seamWarpHookOwner;
                        if (!self->m_calibrationActiveAtomic.load(std::memory_order_acquire))
                        {
                            SoftKvm::KvmState const kvmState = self->m_softKvm
                                ? self->m_softKvm->CurrentState()
                                : SoftKvm::KvmState::Locked;
                            bool const peerHoldsMouseLease = self->m_softKvm
                                && self->m_softKvm->IsPeerHoldingMouseLease();
                            bool const hittingCrossSeam = self->m_softKvm
                                && self->m_softKvm->IsPointHittingCrossDeviceSeam(
                                    static_cast<double>(ms->pt.x),
                                    static_cast<double>(ms->pt.y));
                            std::optional<LocalSeamWarp::LocalSeamWarpResult> warped;
                            {
                                std::lock_guard<std::mutex> lock(self->m_localSeamWarpMutex);
                                warped = self->m_localSeamWarp.ProcessCursorMove(
                                    LocalSeamWarp::Point2D{ static_cast<double>(ms->pt.x), static_cast<double>(ms->pt.y) },
                                    static_cast<int64_t>(GetTickCount64()),
                                    kvmState,
                                    hittingCrossSeam || peerHoldsMouseLease);
                            }
                            if (warped.has_value())
                            {
                                double const dx = warped->warpedPoint.x - static_cast<double>(ms->pt.x);
                                double const dy = warped->warpedPoint.y - static_cast<double>(ms->pt.y);
                                if (std::hypot(dx, dy) >= 1.5)
                                {
                                    g_seamWarpSelfInjecting.store(true, std::memory_order_release);
                                    ::SetCursorPos(
                                        static_cast<int>(std::lround(warped->warpedPoint.x)),
                                        static_cast<int>(std::lround(warped->warpedPoint.y)));
                                    g_seamWarpSelfInjecting.store(false, std::memory_order_release);
                                }
                            }
                        }
                    }
                }
                return CallNextHookEx(nullptr, code, wParam, lParam);
            };

            if (!m_seamWarpStopRequested.load(std::memory_order_acquire))
            {
                HHOOK hook = SetWindowsHookExW(WH_MOUSE_LL, hookProc, GetModuleHandleW(nullptr), 0);
                if (hook)
                {
                    while (!m_seamWarpStopRequested.load(std::memory_order_acquire)
                        && GetMessageW(&msg, nullptr, 0, 0) > 0)
                    {
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                    UnhookWindowsHookEx(hook);
                }
            }
            g_seamWarpHookOwner = nullptr;
            m_seamWarpHookRunning.store(false, std::memory_order_release);
            m_seamWarpMouseThreadId.store(0, std::memory_order_release);
        });
        readyFuture.wait();
    }
    catch (...)
    {
        m_seamWarpHookRunning.store(false, std::memory_order_release);
    }
}

void AppState::StopLocalSeamWarpMouseHook()
{
    m_seamWarpStopRequested.store(true, std::memory_order_release);
    DWORD const tid = m_seamWarpMouseThreadId.load(std::memory_order_acquire);
    if (tid != 0)
    {
        PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    if (m_seamWarpMouseThread.joinable())
    {
        m_seamWarpMouseThread.join();
    }
}

void AppState::UpsertTrustedPeerHistory(
    std::string const& hostId,
    std::string const& hostName,
    std::string const& os,
    std::string const& lastIp)
{
    if (hostId.empty()) return;
    Config::TrustedPeerSlot slot{};
    slot.hostId = hostId;
    slot.hostName = hostName.empty() ? hostId : hostName;
    slot.os = PeerProtocol::NormalizeOsTag(os);
    slot.lastIp = lastIp;
    Config::UpsertTrustedPeerSlot(slot);
    m_trustedPeerSlots = Config::LoadTrustedPeerSlots();
}

void AppState::SwitchToTrustedPeerSlot(int slotIndex)
{
    if (slotIndex < 0 || slotIndex >= static_cast<int>(m_trustedPeerSlots.size())) return;
    auto const slot = m_trustedPeerSlots[static_cast<size_t>(slotIndex)];
    if (slot.hostId.empty()) return;

    PeerProtocol::TrustedPeerRecord rec{};
    rec.peerHostId = slot.hostId;
    rec.peerHostName = slot.hostName.empty() ? slot.hostId : slot.hostName;
    rec.peerOs = PeerProtocol::NormalizeOsTag(slot.os);
    rec.pairedAtMs = CanonicalNowMs();

    m_peerConfig.trustedPeer = rec;
    Config::SavePeerLinkConfig(m_peerConfig);
    if (m_peerLink)
    {
        m_peerLink->UpdateConfig(m_peerConfig);
        if (!m_peerLink->ConnectToHost(slot.hostId) && !slot.lastIp.empty())
        {
            m_peerLink->ConnectToIp(slot.lastIp);
        }
    }
    MiDisplay::AppLogger::Shared().Info(
        "Switched trusted peer slot to " + rec.peerHostName + " (" + rec.peerHostId + ")",
        MiDisplay::LogCategory::Topology);
    Notify();
}

void AppState::RemoveTrustedPeerSlot(int slotIndex)
{
    if (slotIndex < 0 || slotIndex >= static_cast<int>(m_trustedPeerSlots.size())) return;
    std::string const hostId = m_trustedPeerSlots[static_cast<size_t>(slotIndex)].hostId;
    if (m_peerConfig.trustedPeer.has_value() && m_peerConfig.trustedPeer->peerHostId == hostId)
    {
        UnpairPeer();
    }
    Config::RemoveTrustedPeerSlot(hostId);
    m_trustedPeerSlots = Config::LoadTrustedPeerSlots();
    Notify();
}

std::string AppState::BuildDiagnosticReportMarkdown() const
{
    DiagnosticReport::ReportInput input{};
    input.appVersion = MIDISPLAY_VERSION_STR;
    input.osPlatform = "Windows";
    input.osVersion = QueryWindowsOsVersionUtf8();
    input.defaultAudioOutputCategory = MapAudioCategoryForReport(m_activeAudioOutput.category);
    input.audioRoutingPolicy = (m_audioRoutingMode == AudioVolumeRoutingMode::AlwaysControlCursorMonitor)
        ? "AlwaysControlCursorMonitor"
        : "FollowActiveOutputDevice";
    input.localSeamWarpEnabled = m_localSeamWarpEnabled;
    input.localSeamWarpRecommended = m_localSeamWarpRecommended;

    DiagnosticReport::SanitizationContext ctx{};
    ctx.hostName = Config::LocalComputerNameUtf8();
    ctx.userName = QueryCurrentUserNameUtf8();
    if (!m_activeAudioOutput.friendlyName.empty()
        && input.defaultAudioOutputCategory != DiagnosticReport::AudioOutputCategory::HdmiDp)
    {
        ctx.rawAudioDeviceNames.push_back(m_activeAudioOutput.friendlyName);
    }

    for (auto const& disp : m_displays)
    {
        if (disp.edidSerialNumber != 0)
        {
            char serHex[16]{};
            std::snprintf(serHex, sizeof(serHex), "%08X", disp.edidSerialNumber);
            ctx.knownSerialNumbers.push_back(serHex);
        }

        DiagnosticReport::DisplayReportEntry d{};
        d.edidVendorCode = DiagnosticReport::NormalizeEdidVendorCode(Util::WideToUtf8(disp.EdidHardwareId()));
        d.modelName = Util::WideToUtf8(disp.friendlyName.empty() ? disp.gdiDeviceName : disp.friendlyName);
        d.resolutionWidth = disp.pixelWidth > 0 ? disp.pixelWidth : disp.bounds.Width();
        d.resolutionHeight = disp.pixelHeight > 0 ? disp.pixelHeight : disp.bounds.Height();
        auto [owMm, ohMm] = EffectiveDisplaySizeMm(disp);
        d.physicalWidthMm = owMm;
        d.physicalHeightMm = ohMm;

        bool const hdrActive = !disp.gdiDeviceName.empty()
            && SystemDisplay::IsDisplayAdvancedColorEnabled(disp.gdiDeviceName);
        d.hdrState = hdrActive ? DiagnosticReport::HdrState::HdrActive : DiagnosticReport::HdrState::Sdr;

        if (disp.isBuiltin)
        {
            SystemDisplay::DisplayControlCapabilities caps{};
            caps.wmiBrightnessAvailable = m_builtinBrightnessSupported;
            caps.advancedColorEnabled = hdrActive;
            caps.forceAlphaOverlay = m_forceAlphaOverlayKeys.contains(disp.stableKey);
            d.controlTier = MapControlTierForReport(SystemDisplay::ClassifyDisplayControlTier(disp, caps));
            d.capabilitiesNote = m_builtinBrightnessSupported ? "WMI/LCD Built-in" : "Fallback Dimming";
        }
        else if (disp.IsConfigurableSmartMonitor())
        {
            d.controlTier = DiagnosticReport::ControlTier::Tier1;
            d.capabilitiesNote = "Smart BLE/ADB";
            if (!m_displayMapping.monitorIdByDisplayKey.contains(disp.stableKey))
            {
                for (auto const& mon : m_monitors)
                {
                    if (mon->isSyntheticExternal && mon->physicalDisplayKey == disp.stableKey)
                    {
                        d.controlTier = MapControlTierForReport(mon->controlTier);
                        if (mon->ddcBrightness.supported) d.supportedVcpCodes.push_back(DdcProtocol::kVcpBrightness);
                        if (mon->ddcContrast.supported) d.supportedVcpCodes.push_back(DdcProtocol::kVcpContrast);
                        if (mon->ddcInputSupported) d.supportedVcpCodes.push_back(DdcProtocol::kVcpInputSource);
                        if (mon->ddcVolume.supported) d.supportedVcpCodes.push_back(DdcProtocol::kVcpSpeakerVolume);
                        if (mon->ddcMute.supportsVcpMute) d.supportedVcpCodes.push_back(DdcProtocol::kVcpAudioMute);
                        if (mon->ddcBrightness.writeOnlyBlindFallback) d.capabilitiesNote = "UnpairedSmartFallback/BlindWrite";
                        else if (mon->forceAlphaOverlay) d.capabilitiesNote = "UnpairedSmartFallback/ForceAlpha";
                        else d.capabilitiesNote = "UnpairedSmartFallback";
                        break;
                    }
                }
            }
        }
        else
        {
            d.controlTier = DiagnosticReport::ControlTier::Tier3;
            for (auto const& mon : m_monitors)
            {
                if (mon->isSyntheticExternal && mon->physicalDisplayKey == disp.stableKey)
                {
                    d.controlTier = MapControlTierForReport(mon->controlTier);
                    if (mon->ddcBrightness.supported) d.supportedVcpCodes.push_back(DdcProtocol::kVcpBrightness);
                    if (mon->ddcContrast.supported) d.supportedVcpCodes.push_back(DdcProtocol::kVcpContrast);
                    if (mon->ddcInputSupported) d.supportedVcpCodes.push_back(DdcProtocol::kVcpInputSource);
                    if (mon->ddcVolume.supported) d.supportedVcpCodes.push_back(DdcProtocol::kVcpSpeakerVolume);
                    if (mon->ddcMute.supportsVcpMute) d.supportedVcpCodes.push_back(DdcProtocol::kVcpAudioMute);
                    if (mon->ddcBrightness.writeOnlyBlindFallback) d.capabilitiesNote = "BlindWrite";
                    else if (mon->forceAlphaOverlay) d.capabilitiesNote = "ForceAlpha";
                    break;
                }
            }
        }
        input.displays.push_back(std::move(d));
    }

    // 实时注入 [AudioTopoBind] 双表快照（端点绑定 + 物理目标显示器硬件线索）
    {
        input.includeAudioTopoSection = true;
        std::string const topoLocalHostId = LocalAudioHostId();
        std::vector<AudioMixer::OnlineDisplaySpeakerTarget> topoTargets;
        auto const topoCatalog = BuildCombinedAudioCatalog(&topoTargets);
        auto const topoResolved = BuildResolvedPhysicalTopology();
        auto const topoProj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(topoCatalog, topoResolved);
        auto const topoHwHints = m_audioEngine
            ? m_audioEngine->GetLocalOutputHardwareHints()
            : std::map<std::string, AudioMixer::LocalSpeakerHardwareHint>{};

        std::vector<AudioMixer::AudioEndpointDescriptor const*> topoDisplayEps;
        topoDisplayEps.reserve(topoCatalog.size());
        for (auto const& ep : topoCatalog)
        {
            if (ep.isInput || ep.kind != AudioMixer::AudioEndpointKind::DisplaySpeaker) continue;
            topoDisplayEps.push_back(&ep);
        }
        std::sort(topoDisplayEps.begin(), topoDisplayEps.end(),
            [](AudioMixer::AudioEndpointDescriptor const* a, AudioMixer::AudioEndpointDescriptor const* b) {
                return a->globalId < b->globalId;
            });

        for (auto const* epPtr : topoDisplayEps)
        {
            auto const& ep = *epPtr;
            DiagnosticReport::AudioTopoEndpointReportEntry epEntry{};
            epEntry.hostTag = (ep.hostId == topoLocalHostId) ? "local" : "peer";
            epEntry.uid = ep.platformUid;
            epEntry.name = ep.displayName;
            epEntry.epCid = "-";
            epEntry.epTr = "-";
            epEntry.jackConn = "none";
            epEntry.portId = "-";
            epEntry.edidIds = "-";
            epEntry.sinkDesc = "-";
            epEntry.boundKey = (ep.physicalDisplayKey.has_value() && !ep.physicalDisplayKey->empty())
                ? *ep.physicalDisplayKey
                : "<unbound>";
            epEntry.visible = topoProj.IsEndpointVisible(ep.globalId);
            epEntry.projName = topoProj.ProjectedNameFor(ep);

            if (ep.hostId == topoLocalHostId)
            {
                AudioMixer::LocalSpeakerHardwareHint const* hint = nullptr;
                if (auto itHint = topoHwHints.find(ep.platformUid); itHint != topoHwHints.end())
                {
                    hint = &itHint->second;
                }
                else if (auto itHint2 = topoHwHints.find(ep.globalId); itHint2 != topoHwHints.end())
                {
                    hint = &itHint2->second;
                }
                std::string epTr;
                if (hint != nullptr)
                {
                    std::string const cid = AudioMixer::NormalizeContainerIdUtf8(hint->containerId);
                    if (!cid.empty()) epEntry.epCid = cid;
                    epTr = AudioMixer::NormalizeAudioTransportFamily(hint->jackConnType);
                    if (epTr.empty())
                    {
                        epTr = AudioMixer::NormalizeAudioTransportFamily(hint->transportFamily);
                    }
                    if (!hint->jackConnType.empty())
                    {
                        epEntry.jackConn = hint->jackConnType;
                    }
                    else if (hint->hasJackSinkInfo)
                    {
                        epEntry.jackConn = "other";
                    }
                    epEntry.portId = AudioMixer::FormatPackedLuidDiag(hint->sinkPortLuid);
                    epEntry.edidIds = AudioMixer::FormatEdidIdsDiag(
                        hint->edidManufacturerId, hint->edidProductCodeId);
                    if (!hint->sinkDescription.empty())
                    {
                        epEntry.sinkDesc = hint->sinkDescription;
                    }
                }
                if (epTr.empty())
                {
                    epTr = AudioMixer::NormalizeAudioTransportFamily(
                        AudioMixer::CatalogMatchDetail::ExtractDisplayInterfaceTag(ep.displayName));
                }
                if (epTr.empty() && hint != nullptr && !hint->sinkDescription.empty())
                {
                    epTr = AudioMixer::NormalizeAudioTransportFamily(
                        AudioMixer::CatalogMatchDetail::ExtractDisplayInterfaceTag(hint->sinkDescription));
                }
                if (epTr.empty() && hint != nullptr && !hint->deviceDesc.empty())
                {
                    epTr = AudioMixer::NormalizeAudioTransportFamily(
                        AudioMixer::CatalogMatchDetail::ExtractDisplayInterfaceTag(hint->deviceDesc));
                }
                if (!epTr.empty()) epEntry.epTr = epTr;
            }
            input.audioTopoEndpoints.push_back(std::move(epEntry));
        }

        std::sort(topoTargets.begin(), topoTargets.end(),
            [](AudioMixer::OnlineDisplaySpeakerTarget const& a, AudioMixer::OnlineDisplaySpeakerTarget const& b) {
                if (a.physicalDisplayKey != b.physicalDisplayKey) return a.physicalDisplayKey < b.physicalDisplayKey;
                return a.displayId < b.displayId;
            });
        for (auto const& tgt : topoTargets)
        {
            if (tgt.edidSerialNumber != 0u)
            {
                char tgtSerHex[16]{};
                std::snprintf(tgtSerHex, sizeof(tgtSerHex), "%08X", tgt.edidSerialNumber);
                ctx.knownSerialNumbers.push_back(tgtSerHex);
            }
            DiagnosticReport::AudioTopoTargetReportEntry tgtEntry{};
            tgtEntry.displayKey = tgt.physicalDisplayKey.empty() ? tgt.displayId : tgt.physicalDisplayKey;
            tgtEntry.name = tgt.friendlyName;
            tgtEntry.active = !tgt.isInactive;
            std::string const tgtCid = AudioMixer::NormalizeContainerIdUtf8(tgt.containerId);
            tgtEntry.targetCid = tgtCid.empty() ? "-" : tgtCid;
            std::string const tgtTr = AudioMixer::NormalizeAudioTransportFamily(tgt.transportFamily);
            tgtEntry.targetTr = tgtTr.empty() ? "-" : tgtTr;
            tgtEntry.adapterLuid = AudioMixer::FormatPackedLuidDiag(tgt.adapterLuid);
            tgtEntry.vidpnTargetId = tgt.hasVidpnTargetId ? std::to_string(tgt.vidpnTargetId) : "-";
            tgtEntry.connectorInstance = tgt.connectorInstance;
            tgtEntry.edidIds = AudioMixer::FormatEdidIdsDiag(
                tgt.edidManufacturerId, tgt.edidProductCodeId);
            input.audioTopoTargets.push_back(std::move(tgtEntry));
        }
    }

    std::string md = DiagnosticReport::BuildSanitizedReport(input, ctx).markdown;
    std::ostringstream kvmOss;
    kvmOss << "\n## Symmetric KVM & PeerClockSync\n\n"
           << "- **Mode**: Symmetric Peer-to-Peer (Roleless)\n"
           << "- **Peer Connected**: " << (m_peerState.controlConnected ? "yes" : "no") << "\n"
           << "- **Peer Supports Symmetric v2**: " << (m_peerState.peerSupportsSymmetricV2 ? "yes" : "no") << "\n"
           << "- **KVM Pooled Active**: " << (KvmCrossingActive() ? "yes" : "no") << "\n"
           << "- **Cursor Locked On Screen**: " << (KvmCursorLockedOnPeer() ? "yes" : "no") << "\n"
           << "- **Clock Synchronized**: " << (m_peerState.clockSynchronized ? "yes" : "no") << "\n"
           << "- **Clock minRttUs**: " << m_peerState.clockMinRttUs << " us\n"
           << "- **Clock epsilonUs**: " << m_peerState.clockEpsilonUs << " us\n"
           << "- **Clock Offset (peer - local)**: " << m_peerState.clockPeerMinusLocalOffsetUs << " us\n";
    md += kvmOss.str();
    return md;
}

void AppState::OnDiagnosticLogsCleared()
{
    m_audioTopoDiagDeduper.Reset();
    m_lastDiagSummaryText.clear();
    UpdateRuntimeDiagnosticSummary();
    if (m_audioEngine || !m_localAudioCatalog.outputs.empty() || !m_remoteAudioCatalogs.empty())
    {
        std::vector<AudioMixer::OnlineDisplaySpeakerTarget> targets;
        auto const catalog = BuildCombinedAudioCatalog(&targets);
        auto const resolved = BuildResolvedPhysicalTopology();
        auto const proj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(catalog, resolved);
        LogAudioTopologyBindingDiagnostics(catalog, targets, resolved, proj);
    }
}

void AppState::CopyDiagnosticReportToClipboard()
{
    std::string const md = BuildDiagnosticReportMarkdown();
    std::wstring const wide = Util::Utf8ToWide(md);
    bool copied = false;
    if (OpenClipboard(nullptr) != FALSE)
    {
        EmptyClipboard();
        size_t const bytes = (wide.size() + 1) * sizeof(wchar_t);
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (hMem)
        {
            void* dst = GlobalLock(hMem);
            if (dst)
            {
                std::memcpy(dst, wide.c_str(), bytes);
                GlobalUnlock(hMem);
                if (SetClipboardData(CF_UNICODETEXT, hMem) != nullptr)
                {
                    copied = true;
                }
                else
                {
                    GlobalFree(hMem);
                }
            }
            else
            {
                GlobalFree(hMem);
            }
        }
        CloseClipboard();
    }
    m_diagnosticFeedback = copied
        ? L"已复制脱敏诊断报告至剪贴板"
        : L"写入剪贴板失败，请重试";
    Notify();
}

void AppState::ExportDiagnosticReportToFile()
{
    std::string const md = BuildDiagnosticReportMarkdown();
    std::wstring dir;
    wchar_t profileBuf[MAX_PATH]{};
    DWORD const n = GetEnvironmentVariableW(L"USERPROFILE", profileBuf, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
    {
        dir = std::wstring(profileBuf, n) + L"\\Downloads";
    }
    else
    {
        wchar_t tmpBuf[MAX_PATH]{};
        DWORD const tn = GetTempPathW(MAX_PATH, tmpBuf);
        if (tn > 0 && tn < MAX_PATH) dir = std::wstring(tmpBuf, tn);
    }
    if (!dir.empty() && dir.back() == L'\\') dir.pop_back();
    std::wstring const outPath = dir + L"\\MiDisplay-Compatibility-Report.md";

    bool written = false;
    try
    {
        std::ofstream ofs(std::filesystem::path(outPath), std::ios::binary | std::ios::trunc);
        if (ofs.is_open())
        {
            ofs.write(md.data(), static_cast<std::streamsize>(md.size()));
            ofs.flush();
            written = ofs.good();
        }
    }
    catch (...)
    {
        written = false;
    }

    if (written)
    {
        m_diagnosticFeedback = L"已导出脱敏报告至下载目录";
        ClipboardAndFileSync::OpenFolderAndSelectPath(outPath, dir);
    }
    else
    {
        m_diagnosticFeedback = L"导出诊断报告失败";
    }
    Notify();
}

void AppState::SetDiagnosticFeedback(std::wstring const& message)
{
    if (m_diagnosticFeedback == message) return;
    m_diagnosticFeedback = message;
    Notify();
}

// =============================================================================
// Phase 5 跨设备三栏音频混合器协调器（守护进程内驻留）
// =============================================================================

namespace
{
    std::string BytesToLowerHex(uint8_t const* data, size_t len)
    {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(len * 2);
        for (size_t i = 0; i < len; ++i)
        {
            out.push_back(kHex[(data[i] >> 4) & 0x0Fu]);
            out.push_back(kHex[data[i] & 0x0Fu]);
        }
        return out;
    }

    bool HexToBytes16(std::string_view hex, std::array<uint8_t, AudioMixer::kSessionKeyBytes>& out) noexcept
    {
        if (hex.size() != AudioMixer::kSessionKeyBytes * 2) return false;
        auto nibble = [](char c) noexcept -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        for (size_t i = 0; i < AudioMixer::kSessionKeyBytes; ++i)
        {
            int const hi = nibble(hex[i * 2]);
            int const lo = nibble(hex[i * 2 + 1]);
            if (hi < 0 || lo < 0) return false;
            out[i] = static_cast<uint8_t>((hi << 4) | lo);
        }
        return true;
    }
} // namespace

AudioMixer::EntityVersionStamp AppState::NextAudioStamp()
{
    ++m_audioLamportClock;
    return AudioMixer::EntityVersionStamp{ m_audioLamportClock, LocalAudioHostId() };
}

std::string AppState::LocalAudioHostId() const
{
    if (!m_peerConfig.localHostId.empty())
    {
        return m_peerConfig.localHostId;
    }
    if (!m_peerState.localHostId.empty())
    {
        return m_peerState.localHostId;
    }
    return m_hostId.empty() ? std::string("win-local") : m_hostId;
}

std::string AppState::FormatPeerUdpTarget(PeerLink::StateSnapshot const& snap)
{
    if (LanScanner::IsIPv6LinkLocal(snap.activePeerIp) && snap.activePeerScopeId != 0u)
    {
        return snap.activePeerIp + "%" + std::to_string(snap.activePeerScopeId);
    }
    return snap.activePeerIp;
}

std::string AppState::LocalAudioHostShortName() const
{
    std::string name = Config::LocalComputerNameUtf8();
    if (name.empty()) return "Windows";
    if (name.size() > 16)
    {
        size_t cut = 16;
        // 按 UTF-8 码点边界安全截断，避免中文计算机名在多字节续字节中间截断导致乱码
        while (cut > 0 && (static_cast<unsigned char>(name[cut]) & 0xC0u) == 0x80u)
        {
            --cut;
        }
        name.resize(cut);
        if (name.empty()) return "Windows";
    }
    return name;
}

std::vector<std::string> AppState::OnlineAudioHostIds() const
{
    std::vector<std::string> ids;
    std::string const localHostId = LocalAudioHostId();
    if (!localHostId.empty())
    {
        ids.push_back(localHostId);
    }
    if (m_peerState.controlConnected && !m_peerState.peerHostId.empty())
    {
        ids.push_back(m_peerState.peerHostId);
    }
    return AudioMixer::NormalizeRoutedHostIds(ids);
}

void AppState::StartAudioMixer()
{
    if (m_audioEngine && m_audioEngine->IsRunning())
    {
        return;
    }

    // 生成本会话 128-bit UDP 媒体鉴别密钥
    {
        std::random_device rd;
        for (size_t i = 0; i < m_localAudioSessionKey.size(); ++i)
        {
            m_localAudioSessionKey[i] = static_cast<uint8_t>(rd() & 0xFFu);
        }
        m_localAudioSessionKeyHex = BytesToLowerHex(m_localAudioSessionKey.data(), m_localAudioSessionKey.size());
    }

    m_lastRequestedHwVolumeByUid.clear();
    m_audioStepDedupWindow.Reset();

    m_audioEngine = std::make_unique<AudioMixer::AudioMixerEngine>();
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;

    AudioMixer::EngineCallbacks cbs{};
    cbs.onLocalCatalogChanged = [weakSelf, dispatch](AudioMixer::AudioCatalogSyncPacket const& catalog) {
        dispatch([weakSelf, catalog]() {
            auto self = weakSelf.lock();
            if (!self) return;

            // RC-2A：捕获此前因断连防社死处于挂起离线态的个人耳机集合（并保留仍离线者的挂起墓碑直至真正重连）
            std::unordered_set<std::string> previouslySuspendedHeadphoneIds;
            std::vector<AudioMixer::AudioEndpointDescriptor> previouslySuspendedHeadphones;
            for (auto const& prevOut : self->m_localAudioCatalog.outputs)
            {
                if (AudioMixer::IsPersonalHeadphoneOutput(prevOut.kind)
                    && prevOut.isSuspendedByDisconnect
                    && !prevOut.isOnline)
                {
                    previouslySuspendedHeadphoneIds.insert(prevOut.globalId);
                    previouslySuspendedHeadphones.push_back(prevOut);
                }
            }

            self->m_localAudioCatalog = catalog;
            std::unordered_set<std::string> liveOutputIds;
            liveOutputIds.reserve(self->m_localAudioCatalog.outputs.size());
            for (auto const& o : self->m_localAudioCatalog.outputs)
            {
                liveOutputIds.insert(o.globalId);
            }
            for (auto const& suspendedHp : previouslySuspendedHeadphones)
            {
                if (!liveOutputIds.contains(suspendedHp.globalId))
                {
                    self->m_localAudioCatalog.outputs.push_back(suspendedHp);
                }
            }

            // 热插拔后同步刷新脏硬件音量缓存：清理离线端点并为新上线端点注入真实 OS 状态，防止冗余刷写
            std::map<std::string, AudioMixer::CoalescedRoutingCoordinator::HwVolumeRequest> nextHwCache;
            bool anyHeadphoneReconnected = false;
            for (auto const& o : catalog.outputs)
            {
                bool const reconnectedHeadphone = o.isOnline
                    && !o.isSuspendedByDisconnect
                    && AudioMixer::IsPersonalHeadphoneOutput(o.kind)
                    && previouslySuspendedHeadphoneIds.contains(o.globalId);
                if (reconnectedHeadphone)
                {
                    std::optional<AudioMixer::LocalEndpointOsState> osSt;
                    if (self->m_audioEngine)
                    {
                        osSt = self->m_audioEngine->GetLocalOutputOsState(o.platformUid);
                    }
                    bool const supportsHwVol = (o.gainMode == AudioMixer::OutputGainControlMode::OsEndpointHardware)
                        && osSt.has_value();
                    int const hwVol = osSt
                        ? std::clamp(osSt->volume0To100, 0, 100)
                        : AudioMixer::kDefaultOutputRestoreVolume;
                    bool const hwMuted = osSt ? osSt->muted : false;
                    (void)AudioMixer::StateReducer::HandlePersonalHeadphoneReconnected(
                        self->m_audioState,
                        o.globalId,
                        hwVol,
                        hwMuted,
                        supportsHwVol,
                        self->NextAudioStamp());
                    anyHeadphoneReconnected = true;
                    continue;
                }

                auto prevIt = self->m_lastRequestedHwVolumeByUid.find(o.platformUid);
                if (prevIt != self->m_lastRequestedHwVolumeByUid.end())
                {
                    nextHwCache[o.platformUid] = prevIt->second;
                }
                else if (self->m_audioEngine)
                {
                    if (auto osSt = self->m_audioEngine->GetLocalOutputOsState(o.platformUid))
                    {
                        nextHwCache[o.platformUid] = AudioMixer::CoalescedRoutingCoordinator::HwVolumeRequest{
                            std::clamp(osSt->volume0To100, 0, 100),
                            osSt->muted
                        };
                    }
                }
            }
            for (auto const& m : catalog.mics)
            {
                auto prevIt = self->m_lastRequestedHwVolumeByUid.find(m.platformUid);
                if (prevIt != self->m_lastRequestedHwVolumeByUid.end())
                {
                    nextHwCache[m.platformUid] = prevIt->second;
                }
                else if (self->m_audioEngine)
                {
                    if (auto osSt = self->m_audioEngine->GetLocalMicOsState(m.platformUid))
                    {
                        nextHwCache[m.platformUid] = AudioMixer::CoalescedRoutingCoordinator::HwVolumeRequest{
                            std::clamp(osSt->volume0To100, 0, 100),
                            osSt->muted
                        };
                    }
                }
            }
            self->m_lastRequestedHwVolumeByUid = std::move(nextHwCache);
            self->ApplyPersistedAudioAcousticOffsets();
            self->EnsureAudioMixerDefaults();
            self->ReconcilePhysicalTopologyAudio();
            self->SyncAudioMixerRoutingAndHardware();
            self->SendAudioCatalogSyncToPeer();
            if (anyHeadphoneReconnected)
            {
                self->SendAudioStateSyncToPeer();
            }
            self->Notify();
        });
    };
    cbs.onEndpointHardwareVolumeChanged = [weakSelf, dispatch](std::string const& endpointGlobalId, int volume0To100, bool muted) {
        dispatch([weakSelf, endpointGlobalId, volume0To100, muted]() {
            if (auto self = weakSelf.lock())
            {
                self->HandleAudioHardwareVolumeChanged(endpointGlobalId, volume0To100, muted);
            }
        });
    };
    cbs.onMicHardwareVolumeChanged = [weakSelf, dispatch](std::string const& endpointGlobalId, int volume0To100, bool muted) {
        dispatch([weakSelf, endpointGlobalId, volume0To100, muted]() {
            if (auto self = weakSelf.lock())
            {
                self->HandleAudioMicHardwareVolumeChanged(endpointGlobalId, volume0To100, muted);
            }
        });
    };
    cbs.onOutputDeviceDisconnected = [weakSelf, dispatch](std::string const& endpointGlobalId, bool isPersonalHeadphone) {
        dispatch([weakSelf, endpointGlobalId, isPersonalHeadphone]() {
            if (auto self = weakSelf.lock())
            {
                self->HandleAudioOutputDisconnected(endpointGlobalId, isPersonalHeadphone);
            }
        });
    };
    cbs.onDisplayHardwareMuteRequested = [weakSelf, dispatch](
                                             std::string const& endpointGlobalId,
                                             std::string const& linkedDisplayKey,
                                             bool mute) {
        dispatch([weakSelf, endpointGlobalId, linkedDisplayKey, mute]() {
            auto self = weakSelf.lock();
            if (!self) return;
            // 铁律：严禁对非活跃（已切走）共享物理显示器下发 BLE/ADB 或 DDC 硬件静音！
            if (mute)
            {
                auto const resolved = self->BuildResolvedPhysicalTopology();
                auto const catalog = self->BuildCombinedAudioCatalog();
                auto const proj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(catalog, resolved);
                bool blocked = (!endpointGlobalId.empty() && proj.ShouldBlockDisplayHardwareMute(endpointGlobalId));
                if (!blocked && !linkedDisplayKey.empty())
                {
                    for (auto const& ep : catalog)
                    {
                        if (!ep.isInput
                            && ep.linkedDisplayKey.has_value()
                            && *ep.linkedDisplayKey == linkedDisplayKey
                            && proj.ShouldBlockDisplayHardwareMute(ep.globalId))
                        {
                            blocked = true;
                            break;
                        }
                    }
                }
                if (blocked)
                {
                    MiDisplay::AppLogger::Shared().Info(
                        "[Audio] blocked display hardware mute for inactive shared physical monitor endpoint="
                            + endpointGlobalId + " key=" + linkedDisplayKey,
                        MiDisplay::LogCategory::App);
                    return;
                }
            }
            for (auto const& entry : self->m_monitors)
            {
                if (!entry) continue;
                bool const match = (!linkedDisplayKey.empty()
                    && (entry->profile.id == linkedDisplayKey
                        || Util::WideToUtf8(entry->physicalDisplayKey) == linkedDisplayKey));
                if (match && entry->muted != mute)
                {
                    self->ToggleMuteForEntry(entry);
                    break;
                }
            }
        });
    };
    cbs.onAntiEmbarrassmentMuteGuardTriggered = [weakSelf, dispatch](std::string const& /*fallbackId*/, bool /*muted*/) {
        dispatch([weakSelf]() {
            if (auto self = weakSelf.lock())
            {
                self->PublishAudioMixerVolumeHud(L"耳机已断开 · 已自动静音防外放");
            }
        });
    };
    cbs.onOutputEndpointDegradedFallback = [weakSelf, dispatch](std::string const& endpointGlobalId) {
        dispatch([weakSelf, endpointGlobalId]() {
            if (auto self = weakSelf.lock())
            {
                self->HandleAudioOutputDegradedFallback(endpointGlobalId);
            }
        });
    };
    cbs.onDiagnosticsUpdated = [weakSelf, dispatch](AudioMixer::AudioDiagnosticStatsPacket const& stats) {
        dispatch([weakSelf, stats]() {
            auto self = weakSelf.lock();
            if (!self || !self->m_peerLink || !self->m_peerState.controlConnected) return;
            AudioMixer::AudioDiagnosticStatsPacket pkt = stats;
            auto const live = self->EvaluateActiveMicLiveState();
            bool const localCapturingUnmuted = live.activeOnline && live.isLocal
                && live.hasEffectiveRoute && !live.muted;
            if (localCapturingUnmuted && pkt.activeMicLevelPermille.has_value())
            {
                uint16_t const clamped = std::clamp<uint16_t>(*pkt.activeMicLevelPermille, 0u, 1000u);
                pkt.activeMicLevelPermille = clamped;
                self->m_lastSentMicLevelPermille = clamped;
                self->m_lastSentMicLevelMs = self->MonotonicNowMs();
            }
            else if (self->m_lastSentMicLevelPermille != 0u)
            {
                pkt.activeMicLevelPermille = uint16_t{ 0u };
                self->m_lastSentMicLevelPermille = 0u;
                self->m_lastSentMicLevelMs = self->MonotonicNowMs();
            }
            else
            {
                pkt.activeMicLevelPermille.reset();
            }
            self->m_peerLink->SendControlJson(
                PeerProtocol::PeerMessageType::AudioDiagnosticStats,
                AudioMixer::SerializeAudioDiagnosticStats(pkt));
        });
    };
    cbs.onUnknownPeerUdpPacket = [weakSelf, dispatch](uint32_t peerShortId) {
        dispatch([weakSelf, peerShortId]() {
            if (auto self = weakSelf.lock())
            {
                char buf[48]{};
                std::snprintf(buf, sizeof(buf), "unknown_peer_udp(0x%08X)", static_cast<unsigned int>(peerShortId));
                self->MaybeSelfHealMissingPeerAudioSession(buf);
            }
        });
    };
    cbs.onLocalActiveHwLatencyChanged = [weakSelf, dispatch](uint32_t /*quantizedMaxActiveHwLatencyUs*/) {
        dispatch([weakSelf]() {
            if (auto self = weakSelf.lock())
            {
                if (self->m_peerLink && self->m_peerState.controlConnected)
                {
                    self->SendAudioStreamSubscriptionToPeer();
                }
            }
        });
    };

    m_audioEngine->SetLocalSessionKey(m_localAudioSessionKey);
    if (m_audioEngine->Start(LocalAudioHostId(), LocalAudioHostShortName(), std::move(cbs)))
    {
        m_localAudioCatalog = m_audioEngine->GetLocalCatalog();
        ApplyPersistedAudioAcousticOffsets();
        {
            std::ostringstream oss;
            oss << "[Audio] StartAudioMixer ok hostId=" << LocalAudioHostId()
                << " udpPort=" << m_audioEngine->GetBoundUdpPort();
            MiDisplay::AppLogger::Shared().Info(oss.str(), MiDisplay::LogCategory::App);
        }
        // 重放引擎就绪前已抵达的早期对端 0x40 Hello（防止启动竞态永久丢失会话）
        if (m_pendingPeerAudioHello.has_value())
        {
            AudioMixer::AudioSessionHelloPacket pending = std::move(*m_pendingPeerAudioHello);
            m_pendingPeerAudioHello.reset();
            std::array<uint8_t, AudioMixer::kSessionKeyBytes> key16{};
            if (HexToBytes16(pending.sessionKeyHex, key16))
            {
                uint32_t const resolvedShortId = pending.hostShortId != 0u
                    ? pending.hostShortId
                    : AudioMixer::DeriveHostShortId(pending.hostId);
                m_peerAudioHelloFingerprints[pending.hostId] = AudioMixer::PeerAudioHelloFingerprint{
                    pending.sessionKeyHex,
                    pending.udpMediaPort,
                    resolvedShortId
                };
                std::string const pendingPeerPubHex = AudioMixer::MediaPeerPublicHex(pending.capabilities);
                m_peerAudioSecureMediaActive = !pendingPeerPubHex.empty();
                m_peerAudioOpusCapable =
                    std::find(pending.capabilities.begin(), pending.capabilities.end(), "opus-48k") != pending.capabilities.end()
                    || std::find(pending.capabilities.begin(), pending.capabilities.end(), "opus") != pending.capabilities.end();
                PeerLink::StateSnapshot const liveSnap = m_peerLink ? m_peerLink->GetStateSnapshot() : m_peerState;
                m_audioEngine->ConfigurePeerSession(
                    pending.hostId,
                    resolvedShortId,
                    FormatPeerUdpTarget(liveSnap),
                    pending.udpMediaPort,
                    key16,
                    pendingPeerPubHex,
                    std::find(pending.capabilities.begin(), pending.capabilities.end(), "m2-udp-v1") != pending.capabilities.end());
                m_audioEngine->UpdateMediaClock(pending.hostId, AudioMixer::MediaClockOffset(
                    LocalAudioHostId(), pending.hostId, liveSnap.peerOs,
                    liveSnap.clockSynchronized, liveSnap.clockPeerMinusLocalOffsetUs));
                MiDisplay::AppLogger::Shared().Info(
                    "[Audio] replayed early 0x40 hello hostId=" + pending.hostId,
                    MiDisplay::LogCategory::App);
            }
        }
        EnsureAudioMixerDefaults();
        ReconcilePhysicalTopologyAudio();
        if (m_peerState.controlConnected)
        {
            // 确保 0x40 AudioSessionHello 严格先于 SyncAudioMixerRoutingAndHardware（0x45）发送
            SendAudioSessionHandshakeToPeer();
        }
        SyncAudioMixerRoutingAndHardware();
        Notify();
    }
    else
    {
        std::ostringstream oss;
        oss << "[Audio] StartAudioMixer failed hostId=" << LocalAudioHostId();
        MiDisplay::AppLogger::Shared().Warn(oss.str(), MiDisplay::LogCategory::App);
    }
}

std::vector<AudioMixer::AudioEndpointDescriptor> AppState::BuildCombinedAudioCatalog(
    std::vector<AudioMixer::OnlineDisplaySpeakerTarget>* outOnlineTargets) const
{
    std::vector<AudioMixer::AudioEndpointDescriptor> out;
    out.reserve(m_localAudioCatalog.mics.size() + m_localAudioCatalog.outputs.size() + 8);

    for (auto const& m : m_localAudioCatalog.mics) out.push_back(m);

    // 原地将真实本地 WASAPI .DisplaySpeaker 端点与在线/软断开外接屏配对（对齐 macOS AudioMixerCoordinator）：
    // 结合 ContainerID / IKsJackSinkInformation (HDMI vs DP) / EDID / AdapterLuid / DeviceDesc 精确写入 physicalDisplayKey、linkedDisplayKey 与 gainMode
    auto transportFamilyToStr = [](SystemDisplay::DisplayTransportFamily fam) -> std::string {
        switch (fam)
        {
        case SystemDisplay::DisplayTransportFamily::Hdmi: return "hdmi";
        case SystemDisplay::DisplayTransportFamily::Dp: return "dp";
        default: return {};
        }
    };

    std::vector<AudioMixer::AudioEndpointDescriptor> localOutputs = m_localAudioCatalog.outputs;
    std::vector<AudioMixer::OnlineDisplaySpeakerTarget> onlineDisplays;
    onlineDisplays.reserve(m_monitors.size() + m_displays.size() + m_inactiveAvailableDisplays.size());
    std::unordered_set<std::string> seenPhysicalKeysLower;

    auto markPhysicalKeySeen = [&](std::string_view keyUtf8) {
        std::string_view const trimmed = AudioMixer::TrimAsciiWhitespaceView(keyUtf8);
        if (!trimmed.empty())
        {
            seenPhysicalKeysLower.insert(AudioMixer::CatalogMatchDetail::ToAsciiLower(trimmed));
        }
    };
    auto isPhysicalKeySeen = [&](std::string_view keyUtf8) -> bool {
        std::string_view const trimmed = AudioMixer::TrimAsciiWhitespaceView(keyUtf8);
        if (trimmed.empty()) return false;
        return seenPhysicalKeysLower.contains(AudioMixer::CatalogMatchDetail::ToAsciiLower(trimmed));
    };

    auto findActiveDisplay = [&](std::wstring const& key) -> SystemDisplay::DisplayInfo const* {
        if (key.empty()) return nullptr;
        if (auto const* exact = FindCachedDisplay(key)) return exact;
        for (auto const& d : m_displays)
        {
            if (OffHostDisconnect::Detail::DisplayKeysEqual(d.stableKey, key))
            {
                return &d;
            }
        }
        return nullptr;
    };
    auto findCachedDisplayMeta = [&](std::wstring const& key) -> SystemDisplay::DisplayInfo const* {
        if (key.empty()) return nullptr;
        if (auto it = m_cachedDisplayMetaByKey.find(key); it != m_cachedDisplayMetaByKey.end())
        {
            return &it->second;
        }
        for (auto const& [k, v] : m_cachedDisplayMetaByKey)
        {
            if (OffHostDisconnect::Detail::DisplayKeysEqual(k, key))
            {
                return &v;
            }
        }
        return nullptr;
    };
    auto isInManualSoftDisconnect = [&](std::wstring const& key) -> bool {
        if (key.empty()) return false;
        if (m_manualSoftDisconnectedKeys.contains(key)) return true;
        for (auto const& k : m_manualSoftDisconnectedKeys)
        {
            if (OffHostDisconnect::Detail::DisplayKeysEqual(k, key))
            {
                return true;
            }
        }
        return false;
    };
    auto findInactiveDisplay = [&](std::wstring const& key) -> SystemDisplay::InactiveAvailableDisplay const* {
        if (key.empty()) return nullptr;
        for (auto const& inact : m_inactiveAvailableDisplays)
        {
            if (OffHostDisconnect::Detail::DisplayKeysEqual(inact.stableKey, key))
            {
                return &inact;
            }
        }
        return nullptr;
    };
    auto applyDisplayMetaToTarget = [&](
        AudioMixer::OnlineDisplaySpeakerTarget& tgt,
        SystemDisplay::DisplayInfo const* activeDisp,
        SystemDisplay::InactiveAvailableDisplay const* inactDisp,
        SystemDisplay::DisplayInfo const* cachedDisp) {
        if (activeDisp != nullptr)
        {
            if (tgt.containerId.empty()) tgt.containerId = Util::WideToUtf8(activeDisp->containerId);
            if (tgt.transportFamily.empty()) tgt.transportFamily = transportFamilyToStr(activeDisp->transportFamily);
            if (tgt.adapterLuid == 0u) tgt.adapterLuid = activeDisp->adapterLuid;
            if (!tgt.hasVidpnTargetId && activeDisp->hasVidpnTargetId)
            {
                tgt.vidpnTargetId = activeDisp->vidpnTargetId;
                tgt.hasVidpnTargetId = true;
            }
            if (tgt.connectorInstance == 0u) tgt.connectorInstance = activeDisp->connectorInstance;
            if (tgt.edidManufacturerId == 0u) tgt.edidManufacturerId = activeDisp->edidManufactureId;
            if (tgt.edidProductCodeId == 0u) tgt.edidProductCodeId = activeDisp->edidProductCodeId;
            if (tgt.edidSerialNumber == 0u) tgt.edidSerialNumber = activeDisp->edidSerialNumber;
        }
        if (inactDisp != nullptr)
        {
            if (tgt.containerId.empty()) tgt.containerId = Util::WideToUtf8(inactDisp->containerId);
            if (tgt.transportFamily.empty()) tgt.transportFamily = transportFamilyToStr(inactDisp->transportFamily);
            if (tgt.adapterLuid == 0u) tgt.adapterLuid = inactDisp->adapterLuid;
            if (!tgt.hasVidpnTargetId && inactDisp->hasVidpnTargetId)
            {
                tgt.vidpnTargetId = inactDisp->vidpnTargetId;
                tgt.hasVidpnTargetId = true;
            }
            if (tgt.connectorInstance == 0u) tgt.connectorInstance = inactDisp->connectorInstance;
            if (tgt.edidManufacturerId == 0u) tgt.edidManufacturerId = inactDisp->edidManufactureId;
            if (tgt.edidProductCodeId == 0u) tgt.edidProductCodeId = inactDisp->edidProductCodeId;
            if (tgt.edidSerialNumber == 0u) tgt.edidSerialNumber = inactDisp->edidSerialNumber;
        }
        if (cachedDisp != nullptr)
        {
            if (tgt.containerId.empty()) tgt.containerId = Util::WideToUtf8(cachedDisp->containerId);
            if (tgt.transportFamily.empty()) tgt.transportFamily = transportFamilyToStr(cachedDisp->transportFamily);
            if (tgt.adapterLuid == 0u) tgt.adapterLuid = cachedDisp->adapterLuid;
            if (!tgt.hasVidpnTargetId && cachedDisp->hasVidpnTargetId)
            {
                tgt.vidpnTargetId = cachedDisp->vidpnTargetId;
                tgt.hasVidpnTargetId = true;
            }
            if (tgt.connectorInstance == 0u) tgt.connectorInstance = cachedDisp->connectorInstance;
            if (tgt.edidManufacturerId == 0u) tgt.edidManufacturerId = cachedDisp->edidManufactureId;
            if (tgt.edidProductCodeId == 0u) tgt.edidProductCodeId = cachedDisp->edidProductCodeId;
            if (tgt.edidSerialNumber == 0u) tgt.edidSerialNumber = cachedDisp->edidSerialNumber;
        }
    };

    // 两遍扫描 m_monitors：先采集在位活跃物理屏（pass 0），再采集自动软断开钉住屏（pass 1），
    // 并按规范化 physicalDisplayKey 严格去重，防止多 Profile 自愈重映射后同一物理屏重复入表触发伪孪生歧义。
    for (int monitorPass = 0; monitorPass < 2; ++monitorPass)
    {
        for (auto const& entry : m_monitors)
        {
            if (!entry) continue;
            bool const isPinnedSoftOff = (entry->isAutoSoftDisconnected && !entry->pinnedDisplayKey.empty());
            if (monitorPass == 0)
            {
                if (!entry->hasPhysicalDisplay) continue;
            }
            else
            {
                if (entry->hasPhysicalDisplay || !isPinnedSoftOff) continue;
            }
            std::wstring const& physKeyW = !entry->physicalDisplayKey.empty()
                ? entry->physicalDisplayKey
                : entry->pinnedDisplayKey;
            if (physKeyW.empty()) continue;
            std::string const physKey = Util::WideToUtf8(physKeyW);
            if (physKey.empty() || isPhysicalKeySeen(physKey)) continue;

            auto const* activeDisp = findActiveDisplay(physKeyW);
            auto const* inactDisp = findInactiveDisplay(physKeyW);
            auto const* cachedDisp = findCachedDisplayMeta(physKeyW);
            bool isInactive = entry->isAutoSoftDisconnected
                || (activeDisp == nullptr)
                || isInManualSoftDisconnect(physKeyW)
                || (inactDisp != nullptr);
            if (!isInactive && !entry->isSyntheticExternal)
            {
                OffHostDisconnect::MonitorEvaluationInput evalIn{};
                evalIn.monitorId = entry->profile.id;
                evalIn.isOnline = entry->selection.IsOnline();
                evalIn.hasPhysicalDisplay = entry->hasPhysicalDisplay;
                evalIn.physicalDisplayKey = entry->physicalDisplayKey;
                evalIn.isAutoSoftDisconnected = entry->isAutoSoftDisconnected;
                evalIn.pinnedDisplayKey = entry->pinnedDisplayKey;
                evalIn.lockedLocalPort = entry->lockedLocalPort;
                evalIn.pinnedLocalPort = entry->pinnedLocalPort;
                evalIn.currentSource = entry->currentSource;
                evalIn.pendingLocalSwitchTarget = entry->pendingLocalSwitchTarget;
                evalIn.peerConfirmedActiveOnPeer = IsSmartMonitorConfirmedActiveOnPeer(*entry);
                if (!OffHostDisconnect::IsDisplayVisiblyOnLocalHost(evalIn))
                {
                    isInactive = true;
                }
            }

            AudioMixer::OnlineDisplaySpeakerTarget target{};
            target.displayId = entry->profile.id;
            target.friendlyName = Util::WideToUtf8(EntryName(*entry));
            target.supportsBleOrAdb = (!isInactive
                && entry->backendKind == SystemDisplay::DisplayBackendKind::Smart
                && IsEntryOnline(*entry)
                && entry->lastKnownVolume >= 0);
            target.supportsDdc = (!isInactive
                && entry->backendKind == SystemDisplay::DisplayBackendKind::Ddc
                && entry->ddcVolume.supported);
            target.hasPhysicalDisplay = true;
            target.physicalDisplayKey = physKey;
            target.transportFamily = transportFamilyToStr(
                entry->physicalTransportFamily != SystemDisplay::DisplayTransportFamily::Unknown
                    ? entry->physicalTransportFamily
                    : entry->pinnedTransportFamily);
            applyDisplayMetaToTarget(target, activeDisp, inactDisp, cachedDisp);
            target.isInactive = isInactive;
            markPhysicalKeySeen(target.physicalDisplayKey);
            onlineDisplays.push_back(std::move(target));
        }
    }

    // 补充未归入 m_monitors 的在位外接物理屏（确保其也获得 physicalDisplayKey 供物理拓扑去重）
    for (auto const& disp : m_displays)
    {
        if (disp.isBuiltin || disp.stableKey.empty()) continue;
        std::string const physKey = Util::WideToUtf8(disp.stableKey);
        if (isPhysicalKeySeen(physKey)) continue;
        bool const isInactive = isInManualSoftDisconnect(disp.stableKey)
            || (findInactiveDisplay(disp.stableKey) != nullptr);
        AudioMixer::OnlineDisplaySpeakerTarget target{};
        target.friendlyName = Util::WideToUtf8(disp.friendlyName);
        target.hasPhysicalDisplay = true;
        target.physicalDisplayKey = physKey;
        target.isInactive = isInactive;
        applyDisplayMetaToTarget(target, &disp, nullptr, findCachedDisplayMeta(disp.stableKey));
        markPhysicalKeySeen(physKey);
        onlineDisplays.push_back(std::move(target));
    }

    // 补充软断开/非活跃但物理在线的显示器，避免软断开屏丢失 physicalDisplayKey 导致拓扑无法隐藏
    for (auto const& inact : m_inactiveAvailableDisplays)
    {
        if (inact.isBuiltin || inact.stableKey.empty()) continue;
        std::string const physKey = Util::WideToUtf8(inact.stableKey);
        if (isPhysicalKeySeen(physKey)) continue;
        AudioMixer::OnlineDisplaySpeakerTarget target{};
        target.friendlyName = Util::WideToUtf8(inact.friendlyName);
        target.supportsBleOrAdb = false;
        target.supportsDdc = false;
        target.hasPhysicalDisplay = true;
        target.physicalDisplayKey = physKey;
        target.isInactive = true;
        applyDisplayMetaToTarget(target, nullptr, &inact, findCachedDisplayMeta(inact.stableKey));
        markPhysicalKeySeen(physKey);
        onlineDisplays.push_back(std::move(target));
    }

    // 兜底补充手动软断开但瞬态未在 m_inactiveAvailableDisplays 出现的缓存外接物理屏
    for (auto const& manualKeyW : m_manualSoftDisconnectedKeys)
    {
        if (manualKeyW.empty()) continue;
        std::string const manualPhysKey = Util::WideToUtf8(manualKeyW);
        if (isPhysicalKeySeen(manualPhysKey)) continue;
        auto const* cachedDisp = findCachedDisplayMeta(manualKeyW);
        if (!cachedDisp || cachedDisp->isBuiltin) continue;
        AudioMixer::OnlineDisplaySpeakerTarget manualTarget{};
        manualTarget.friendlyName = Util::WideToUtf8(cachedDisp->friendlyName);
        manualTarget.supportsBleOrAdb = false;
        manualTarget.supportsDdc = false;
        manualTarget.hasPhysicalDisplay = true;
        manualTarget.physicalDisplayKey = manualPhysKey;
        manualTarget.isInactive = true;
        applyDisplayMetaToTarget(manualTarget, nullptr, nullptr, cachedDisp);
        markPhysicalKeySeen(manualPhysKey);
        onlineDisplays.push_back(std::move(manualTarget));
    }

    auto const hwHints = m_audioEngine
        ? m_audioEngine->GetLocalOutputHardwareHints()
        : std::map<std::string, AudioMixer::LocalSpeakerHardwareHint>{};
    (void)AudioMixer::BindDisplaySpeakersInPlace(localOutputs, onlineDisplays, hwHints);
    if (outOnlineTargets != nullptr)
    {
        *outOnlineTargets = onlineDisplays;
    }
    for (auto& o : localOutputs) out.push_back(std::move(o));

    for (auto const& [peerId, cat] : m_remoteAudioCatalogs)
    {
        (void)peerId;
        for (auto const& m : cat.mics) out.push_back(m);
        for (auto const& o : cat.outputs) out.push_back(o);
    }
    return out;
}

void AppState::EnsureAudioMixerDefaults()
{
    std::string const localHostId = LocalAudioHostId();
    if (m_audioState.hostSources.find(localHostId) == m_audioState.hostSources.end())
    {
        m_audioState.hostSources[localHostId] = AudioMixer::VolumeMuteState{ 100, 100, false, NextAudioStamp() };
    }
    for (auto& [hid, hSt] : m_audioState.hostSources)
    {
        (void)hid;
        AudioMixer::NormalizeHostSourceState(hSt);
    }

    auto const catalog = BuildCombinedAudioCatalog();
    // 为本机物理麦克风继承真实 OS 音量与静音初值（独立预设，绝不自动激活任何麦克风）
    for (auto const& d : catalog)
    {
        if (!d.isInput || !d.isOnline || d.hostId != localHostId) continue;
        if (m_audioState.micStates.find(d.globalId) != m_audioState.micStates.end()) continue;
        int initVol = AudioMixer::kDefaultMicRestoreVolume;
        bool initMuted = false;
        if (m_audioEngine)
        {
            if (auto micOs = m_audioEngine->GetLocalMicOsState(d.platformUid))
            {
                initVol = std::clamp(micOs->volume0To100, 0, 100);
                initMuted = micOs->muted;
            }
        }
        int const initPreMute = (initVol > 0) ? initVol : AudioMixer::kDefaultMicRestoreVolume;
        m_audioState.micStates[d.globalId] = AudioMixer::VolumeMuteState{
            initVol, initPreMute, initMuted, NextAudioStamp()
        };
    }

    // 麦克风单一真源与无默认激活契约（M5-1.4 / 1.6）：
    // - 冷启动与列表更新绝不自动激活首只在线麦克风；
    // - 当当前激活麦离线/拔出时，立即清空 activeMicGlobalId 与 micReceivers 并清零远端电平。
    if (m_audioState.activeMicGlobalId.has_value() && !m_audioState.activeMicGlobalId->empty())
    {
        bool activeMicOnline = false;
        for (auto const& d : catalog)
        {
            if (d.isInput && d.isOnline && d.globalId == *m_audioState.activeMicGlobalId)
            {
                activeMicOnline = true;
                break;
            }
        }
        if (!activeMicOnline)
        {
            auto const clearStamp = NextAudioStamp();
            std::unordered_set<std::string> priorHosts;
            for (auto const& [hid, enabled] : m_audioState.micReceivers)
            {
                (void)enabled;
                priorHosts.insert(hid);
            }
            for (auto const& [hid, prevStamp] : m_audioState.micReceiverStamps)
            {
                (void)prevStamp;
                priorHosts.insert(hid);
            }
            for (auto const& hid : priorHosts)
            {
                m_audioState.micReceiverStamps[hid] = clearStamp;
            }
            m_audioState.micReceivers.clear();
            m_audioState.activeMicGlobalId.reset();
            m_audioState.activeMicSelectionStamp = clearStamp;
            m_remoteActiveMicLevelPermille.store(0u, std::memory_order_relaxed);
        }
    }
    if (!m_focusedMicGlobalId.empty())
    {
        bool focusedMicOnline = false;
        for (auto const& d : catalog)
        {
            if (d.isInput && d.isOnline && d.globalId == m_focusedMicGlobalId)
            {
                focusedMicOnline = true;
                break;
            }
        }
        if (!focusedMicOnline)
        {
            m_focusedMicGlobalId.clear();
        }
    }
    if (m_audioEngine && m_audioEngine->HasVirtualMicSink())
    {
        m_audioMicHint.clear();
    }

    // 1. 为所有在线发声设备补全初始音量状态：本机端点仅继承真实物理硬件静音态，彻底取消非默认输出强制 muted=true
    std::string const defaultRenderUid = m_audioEngine
        ? m_audioEngine->GetDefaultRenderPlatformUid()
        : std::string{};

    auto resolveInitialOsState = [&](AudioMixer::AudioEndpointDescriptor const& d)
        -> std::optional<AudioMixer::LocalEndpointOsState> {
        if (d.hostId != localHostId) return std::nullopt;
        if (m_audioEngine)
        {
            if (auto st = m_audioEngine->GetLocalOutputOsState(d.platformUid))
            {
                return st;
            }
        }
        if (d.linkedDisplayKey.has_value())
        {
            for (auto const& entry : m_monitors)
            {
                if (entry && entry->profile.id == *d.linkedDisplayKey)
                {
                    AudioMixer::LocalEndpointOsState st{};
                    st.volume0To100 = std::clamp(static_cast<int>(std::lround(entry->volume)), 0, 100);
                    st.muted = entry->muted;
                    return st;
                }
            }
        }
        return std::nullopt;
    };

    auto const resolvedTopo = BuildResolvedPhysicalTopology();
    auto const topoAudioProj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(catalog, resolvedTopo);
    uint64_t const nowMs = MonotonicNowMs();

    std::string localDefaultOutputGlobalId;
    for (auto const& d : catalog)
    {
        if (d.isInput || !d.isOnline || d.isSuspendedByDisconnect || d.hostId != localHostId) continue;
        if (!topoAudioProj.IsEndpointVisible(d.globalId)) continue;
        if (!defaultRenderUid.empty() && d.platformUid == defaultRenderUid)
        {
            localDefaultOutputGlobalId = d.globalId;
            break;
        }
    }
    if (localDefaultOutputGlobalId.empty())
    {
        for (auto const& d : catalog)
        {
            if (d.isInput || !d.isOnline || d.isSuspendedByDisconnect || d.hostId != localHostId) continue;
            if (!topoAudioProj.IsEndpointVisible(d.globalId)) continue;
            localDefaultOutputGlobalId = d.globalId;
            break;
        }
    }

    for (auto const& d : catalog)
    {
        if (d.isInput || !d.isOnline) continue;
        if (m_audioState.outputDevices.find(d.globalId) == m_audioState.outputDevices.end())
        {
            if (d.hostId == localHostId)
            {
                auto const osState = resolveInitialOsState(d);
                int const initVol = osState ? std::clamp(osState->volume0To100, 0, 100) : 50;
                bool const initMuted = osState ? osState->muted : false;
                int const initPreMute = (initVol > 0) ? initVol : 0;
                m_audioState.outputDevices[d.globalId] = AudioMixer::VolumeMuteState{
                    initVol, initPreMute, initMuted, NextAudioStamp()
                };
            }
            else
            {
                // 远端设备在收到 0x42/0x43 之前仅以零戳占位，绝不写本地非零 stamp 抢占对端真值
                m_audioState.outputDevices[d.globalId] = AudioMixer::VolumeMuteState{
                    50, 50, false, AudioMixer::EntityVersionStamp{}
                };
            }
        }

        // 2. Owner-Authoritative 默认路由播种：严禁为远端设备、非活跃共享端口或等待 10s 路由承接的端点写入默认路由！
        if (d.hostId != localHostId || d.isSuspendedByDisconnect)
        {
            continue;
        }
        if (!topoAudioProj.IsEndpointVisible(d.globalId))
        {
            continue;
        }
        if (d.physicalDisplayKey.has_value()
            && !d.physicalDisplayKey->empty()
            && m_monitorAudioTransfers.HasPendingForEndpointKey(
                PhysicalTopology::MakeEndpointKey(d.hostId, *d.physicalDisplayKey),
                nowMs))
        {
            continue;
        }
        if (m_audioState.outputRouteStamps.find(d.globalId) != m_audioState.outputRouteStamps.end())
        {
            continue;
        }
        if (!localDefaultOutputGlobalId.empty() && d.globalId == localDefaultOutputGlobalId)
        {
            m_audioState.outputRoutes[d.globalId] = { localHostId };
            m_audioState.outputRouteStamps[d.globalId] = NextAudioStamp();
        }
        else
        {
            m_audioState.outputRoutes[d.globalId] = {};
            m_audioState.outputRouteStamps[d.globalId] = AudioMixer::EntityVersionStamp{};
        }
    }
}

void AppState::CaptureMonitorAudioTransferOnConfigChange(
    PeerProtocol::PhysicalTopologyConfig const& prevConfig,
    PeerProtocol::PhysicalTopologyConfig const& nextConfig)
{
    std::string const localHostId = LocalAudioHostId();
    if (localHostId.empty()) return;

    auto const changedGroups = PhysicalTopology::ChangedActivePortGroups(prevConfig, nextConfig);
    if (changedGroups.empty()) return;

    auto const catalog = BuildCombinedAudioCatalog();
    std::unordered_map<std::string, std::string> globalIdByNormEp;
    for (auto const& ep : catalog)
    {
        if (ep.isInput || ep.kind != AudioMixer::AudioEndpointKind::DisplaySpeaker) continue;
        if (!ep.physicalDisplayKey.has_value() || ep.physicalDisplayKey->empty()) continue;
        std::string const normEp = AudioMixer::NormalizeTopologyEndpointKey(
            PhysicalTopology::MakeEndpointKey(ep.hostId, *ep.physicalDisplayKey));
        globalIdByNormEp[normEp] = ep.globalId;
        m_lastAudioGlobalIdByNormEndpointKey[normEp] = ep.globalId;
    }

    auto resolveGlobalId = [&](std::string const& epKey) -> std::string {
        std::string const normEp = AudioMixer::NormalizeTopologyEndpointKey(epKey);
        if (auto it = globalIdByNormEp.find(normEp); it != globalIdByNormEp.end())
        {
            return it->second;
        }
        if (auto it2 = m_lastAudioGlobalIdByNormEndpointKey.find(normEp);
            it2 != m_lastAudioGlobalIdByNormEndpointKey.end())
        {
            return it2->second;
        }
        return {};
    };

    auto const onlineHostIds = OnlineAudioHostIds();
    std::unordered_set<std::string> prevActiveNormEps;
    for (auto const& [k, prevEp] : m_lastTopoActiveEndpointByMonitor)
    {
        if (!prevEp.empty())
        {
            prevActiveNormEps.insert(AudioMixer::NormalizeTopologyEndpointKey(prevEp));
        }
    }

    uint64_t const nowMs = MonotonicNowMs();
    for (auto const& grp : changedGroups)
    {
        if (!grp.activePortId.has_value() || grp.activePortId->empty()) continue;
        PeerProtocol::PhysicalPortEntry const* targetPort = nullptr;
        for (auto const& p : grp.ports)
        {
            if (p.portId == *grp.activePortId)
            {
                targetPort = &p;
                break;
            }
        }
        if (!targetPort || !targetPort->endpointKey.has_value() || targetPort->endpointKey->empty()) continue;
        auto parsedTarget = PhysicalTopology::ParseEndpointKey(*targetPort->endpointKey);
        if (!parsedTarget.has_value() || parsedTarget->first != localHostId) continue;

        std::string const targetNormEp = AudioMixer::NormalizeTopologyEndpointKey(*targetPort->endpointKey);
        std::string const monKey = "grp:" + grp.groupId;

        // 若目标端口此前已经是活跃端口（例如 hard:/ep: -> grp: 首次物化），严禁构造迁移覆写正在播放的本机路由！
        if (prevActiveNormEps.contains(targetNormEp))
        {
            continue;
        }

        // 定位切换前的旧活跃端点（优先前版配置 activePortId -> 上次投影缓存 -> 同组此前真实活跃过的端点，严禁回退从未活跃过的对端空路由）
        std::string prevEpKey;
        for (auto const& pg : prevConfig.mergedGroups)
        {
            if (pg.groupId != grp.groupId) continue;
            if (pg.activePortId.has_value() && !pg.activePortId->empty())
            {
                for (auto const& pp : pg.ports)
                {
                    if (pp.portId == *pg.activePortId && pp.endpointKey.has_value() && !pp.endpointKey->empty())
                    {
                        prevEpKey = *pp.endpointKey;
                        break;
                    }
                }
            }
            break;
        }
        if (prevEpKey.empty())
        {
            if (auto it = m_lastTopoActiveEndpointByMonitor.find(monKey);
                it != m_lastTopoActiveEndpointByMonitor.end())
            {
                prevEpKey = it->second;
            }
        }
        if (prevEpKey.empty() || AudioMixer::NormalizeTopologyEndpointKey(prevEpKey) == targetNormEp)
        {
            for (auto const& ep : grp.endpointKeys)
            {
                std::string const normEp = AudioMixer::NormalizeTopologyEndpointKey(ep);
                if (normEp != targetNormEp && prevActiveNormEps.contains(normEp))
                {
                    prevEpKey = ep;
                    break;
                }
            }
        }
        if (prevEpKey.empty() || AudioMixer::NormalizeTopologyEndpointKey(prevEpKey) == targetNormEp)
        {
            continue;
        }

        std::string const oldGlobalId = resolveGlobalId(prevEpKey);
        std::vector<std::string> savedRoutes;
        bool wasFocused = false;
        if (!oldGlobalId.empty())
        {
            savedRoutes = AudioMixer::StateReducer::ResolveEffectiveRoutedHosts(
                m_audioState,
                oldGlobalId,
                onlineHostIds);
            wasFocused = (!m_audioFocusedOutputId.empty() && m_audioFocusedOutputId == oldGlobalId);
        }
        m_monitorAudioTransfers.Register(monKey, *targetPort->endpointKey, savedRoutes, wasFocused, nowMs);
    }
}

void AppState::LogAudioTopologyBindingDiagnostics(
    std::vector<AudioMixer::AudioEndpointDescriptor> const& catalog,
    std::vector<AudioMixer::OnlineDisplaySpeakerTarget> const& onlineTargets,
    PhysicalTopology::ResolvedPhysicalTopology const& resolved,
    AudioMixer::PhysicalTopologyAudioProjection const& proj) const
{
    (void)resolved;
    std::string const localHostId = LocalAudioHostId();
    auto const hwHints = m_audioEngine
        ? m_audioEngine->GetLocalOutputHardwareHints()
        : std::map<std::string, AudioMixer::LocalSpeakerHardwareHint>{};

    std::vector<AudioMixer::AudioEndpointDescriptor const*> displaySpeakers;
    displaySpeakers.reserve(catalog.size());
    for (auto const& ep : catalog)
    {
        if (ep.isInput || ep.kind != AudioMixer::AudioEndpointKind::DisplaySpeaker) continue;
        displaySpeakers.push_back(&ep);
    }
    std::sort(displaySpeakers.begin(), displaySpeakers.end(),
        [](AudioMixer::AudioEndpointDescriptor const* a, AudioMixer::AudioEndpointDescriptor const* b) {
            return a->globalId < b->globalId;
        });

    std::vector<AudioMixer::OnlineDisplaySpeakerTarget const*> sortedTargets;
    sortedTargets.reserve(onlineTargets.size());
    for (auto const& t : onlineTargets)
    {
        sortedTargets.push_back(&t);
    }
    std::sort(sortedTargets.begin(), sortedTargets.end(),
        [](AudioMixer::OnlineDisplaySpeakerTarget const* a, AudioMixer::OnlineDisplaySpeakerTarget const* b) {
            if (a->physicalDisplayKey != b->physicalDisplayKey) return a->physicalDisplayKey < b->physicalDisplayKey;
            return a->displayId < b->displayId;
        });

    std::string sig;
    sig.reserve(displaySpeakers.size() * 240u + sortedTargets.size() * 180u);
    for (size_t i = 0u; i < displaySpeakers.size(); ++i)
    {
        auto const& ep = *displaySpeakers[i];
        std::string epCid;
        std::string epTr;
        std::string jackConn = "none";
        std::string portId = "-";
        std::string edidIds = "-";
        std::string sinkDesc = "-";
        if (ep.hostId == localHostId)
        {
            AudioMixer::LocalSpeakerHardwareHint const* hint = nullptr;
            if (auto it = hwHints.find(ep.platformUid); it != hwHints.end())
            {
                hint = &it->second;
            }
            else if (auto it2 = hwHints.find(ep.globalId); it2 != hwHints.end())
            {
                hint = &it2->second;
            }
            if (hint != nullptr)
            {
                epCid = AudioMixer::NormalizeContainerIdUtf8(hint->containerId);
                epTr = AudioMixer::NormalizeAudioTransportFamily(hint->jackConnType);
                if (epTr.empty())
                {
                    epTr = AudioMixer::NormalizeAudioTransportFamily(hint->transportFamily);
                }
                if (!hint->jackConnType.empty())
                {
                    jackConn = hint->jackConnType;
                }
                else if (hint->hasJackSinkInfo)
                {
                    jackConn = "other";
                }
                portId = AudioMixer::FormatPackedLuidDiag(hint->sinkPortLuid);
                edidIds = AudioMixer::FormatEdidIdsDiag(
                    hint->edidManufacturerId, hint->edidProductCodeId);
                if (!hint->sinkDescription.empty())
                {
                    sinkDesc = hint->sinkDescription;
                }
            }
            if (epTr.empty())
            {
                epTr = AudioMixer::NormalizeAudioTransportFamily(
                    AudioMixer::CatalogMatchDetail::ExtractDisplayInterfaceTag(ep.displayName));
            }
            if (epTr.empty() && hint != nullptr && !hint->sinkDescription.empty())
            {
                epTr = AudioMixer::NormalizeAudioTransportFamily(
                    AudioMixer::CatalogMatchDetail::ExtractDisplayInterfaceTag(hint->sinkDescription));
            }
            if (epTr.empty() && hint != nullptr && !hint->deviceDesc.empty())
            {
                epTr = AudioMixer::NormalizeAudioTransportFamily(
                    AudioMixer::CatalogMatchDetail::ExtractDisplayInterfaceTag(hint->deviceDesc));
            }
        }

        std::string const boundPhys = ep.physicalDisplayKey.value_or("");
        bool const targetInactive = proj.IsEndpointInactive(ep.globalId);
        bool const topoVis = proj.IsEndpointVisible(ep.globalId);
        std::string const projName = proj.ProjectedNameFor(ep);

        if (i > 0u) sig.append(" | ");
        sig.append("host=");
        sig.append(ep.hostId);
        sig.append(" uid=");
        sig.append(ep.platformUid);
        sig.append(" epName=\"");
        sig.append(ep.displayName);
        sig.append("\" cid=");
        sig.append(epCid.empty() ? "-" : epCid);
        sig.append(" tr=");
        sig.append(epTr.empty() ? "-" : epTr);
        sig.append(" jackConn=");
        sig.append(jackConn);
        sig.append(" portId=");
        sig.append(portId);
        sig.append(" edidIds=");
        sig.append(edidIds);
        sig.append(" sinkDesc=\"");
        sig.append(sinkDesc);
        sig.append("\" boundPhys=");
        sig.append(boundPhys.empty() ? "<unbound>" : boundPhys);
        sig.append(" targetInactive=");
        sig.push_back(targetInactive ? '1' : '0');
        sig.append(" topoVis=");
        sig.push_back(topoVis ? '1' : '0');
        sig.append(" projName=\"");
        sig.append(projName);
        sig.push_back('"');
    }

    if (!sortedTargets.empty())
    {
        if (!sig.empty()) sig.append(" || ");
        sig.append("targets=[");
        for (size_t ti = 0u; ti < sortedTargets.size(); ++ti)
        {
            auto const& tgt = *sortedTargets[ti];
            std::string const tgtCid = AudioMixer::NormalizeContainerIdUtf8(tgt.containerId);
            std::string const tgtTr = AudioMixer::NormalizeAudioTransportFamily(tgt.transportFamily);
            if (ti > 0u) sig.append(" ; ");
            sig.append("displayKey=");
            sig.append(tgt.physicalDisplayKey.empty() ? tgt.displayId : tgt.physicalDisplayKey);
            sig.append(" active=");
            sig.push_back(tgt.isInactive ? '0' : '1');
            sig.append(" targetCid=");
            sig.append(tgtCid.empty() ? "-" : tgtCid);
            sig.append(" targetTr=");
            sig.append(tgtTr.empty() ? "-" : tgtTr);
            sig.append(" adapterLuid=");
            sig.append(AudioMixer::FormatPackedLuidDiag(tgt.adapterLuid));
            sig.append(" vidpnTargetId=");
            sig.append(tgt.hasVidpnTargetId ? std::to_string(tgt.vidpnTargetId) : "-");
            sig.append(" connectorInstance=");
            sig.append(std::to_string(tgt.connectorInstance));
            sig.append(" edidIds=");
            sig.append(AudioMixer::FormatEdidIdsDiag(tgt.edidManufacturerId, tgt.edidProductCodeId));
        }
        sig.push_back(']');
    }

    if (!m_audioTopoDiagDeduper.ShouldEmitAndRecord(sig))
    {
        return;
    }
    MiDisplay::AppLogger::Shared().Info(
        "[AudioTopoBind] " + (sig.empty() ? std::string("<none>") : sig),
        MiDisplay::LogCategory::App);
}

void AppState::ReconcilePhysicalTopologyAudio()
{
    if (!m_audioEngine && m_localAudioCatalog.outputs.empty() && m_remoteAudioCatalogs.empty())
    {
        return;
    }

    std::string const localHostId = LocalAudioHostId();
    if (localHostId.empty())
    {
        return;
    }

    std::vector<AudioMixer::OnlineDisplaySpeakerTarget> onlineTargets;
    auto const catalog = BuildCombinedAudioCatalog(&onlineTargets);
    auto const resolved = BuildResolvedPhysicalTopology();
    auto const proj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(catalog, resolved);
    LogAudioTopologyBindingDiagnostics(catalog, onlineTargets, resolved, proj);
    uint64_t const nowMs = MonotonicNowMs();

    // 记录端点键 -> 最近 globalId 映射，供切源瞬间原对端端点已下线时仍可捕获其切换前路由与焦点
    std::unordered_map<std::string, std::string> liveGlobalIdByNormEp;
    for (auto const& ep : catalog)
    {
        if (ep.isInput || ep.kind != AudioMixer::AudioEndpointKind::DisplaySpeaker) continue;
        if (!ep.physicalDisplayKey.has_value() || ep.physicalDisplayKey->empty()) continue;
        std::string const normEp = AudioMixer::NormalizeTopologyEndpointKey(
            PhysicalTopology::MakeEndpointKey(ep.hostId, *ep.physicalDisplayKey));
        liveGlobalIdByNormEp[normEp] = ep.globalId;
        m_lastAudioGlobalIdByNormEndpointKey[normEp] = ep.globalId;
    }

    auto const onlineHostIds = OnlineAudioHostIds();
    // 1. 侦测共享物理显示器活跃端点切入本机 -> 捕获切换前旧活跃端点路由与焦点并登记 10s 路由承接窗口
    for (auto const& [monKey, newActiveEpKey] : proj.activeEndpointKeyByMonitor)
    {
        auto prevIt = m_lastTopoActiveEndpointByMonitor.find(monKey);
        if (prevIt == m_lastTopoActiveEndpointByMonitor.end()) continue;
        std::string const normPrev = AudioMixer::NormalizeTopologyEndpointKey(prevIt->second);
        std::string const normNew = AudioMixer::NormalizeTopologyEndpointKey(newActiveEpKey);
        if (normPrev.empty() || normNew.empty() || normPrev == normNew) continue;

        auto parsedNew = PhysicalTopology::ParseEndpointKey(newActiveEpKey);
        if (!parsedNew.has_value() || parsedNew->first != localHostId) continue;

        std::string oldGlobalId;
        if (auto it = liveGlobalIdByNormEp.find(normPrev); it != liveGlobalIdByNormEp.end())
        {
            oldGlobalId = it->second;
        }
        else if (auto it2 = m_lastAudioGlobalIdByNormEndpointKey.find(normPrev);
                 it2 != m_lastAudioGlobalIdByNormEndpointKey.end())
        {
            oldGlobalId = it2->second;
        }

        std::vector<std::string> savedRoutes;
        bool wasFocused = false;
        if (!oldGlobalId.empty())
        {
            savedRoutes = AudioMixer::StateReducer::ResolveEffectiveRoutedHosts(
                m_audioState,
                oldGlobalId,
                onlineHostIds);
            wasFocused = (!m_audioFocusedOutputId.empty() && m_audioFocusedOutputId == oldGlobalId);
        }
        if (!m_monitorAudioTransfers.HasPendingForEndpointKey(newActiveEpKey, nowMs))
        {
            m_monitorAudioTransfers.Register(monKey, newActiveEpKey, savedRoutes, wasFocused, nowMs);
            MiDisplay::AppLogger::Shared().Info(
                "[Audio] registered 10s topology audio transfer monitor=" + monKey
                    + " target=" + newActiveEpKey
                    + " routes=" + std::to_string(savedRoutes.size())
                    + " wasFocused=" + (wasFocused ? "1" : "0"),
                MiDisplay::LogCategory::App);
        }
    }

    bool routingChanged = false;

    // 2. 本机非活跃 DisplaySpeaker 自动去活：清空 outputRoutes 并广播 0x43，严禁静音共享显示器功放！
    for (auto const& ep : catalog)
    {
        if (ep.isInput || ep.hostId != localHostId || ep.kind != AudioMixer::AudioEndpointKind::DisplaySpeaker)
        {
            continue;
        }
        if (!proj.IsEndpointInactive(ep.globalId))
        {
            continue;
        }
        auto rIt = m_audioState.outputRoutes.find(ep.globalId);
        if (rIt != m_audioState.outputRoutes.end() && !rIt->second.empty())
        {
            auto const stamp = NextAudioStamp();
            AudioMixer::StateReducer::DisconnectAllOutputRoutes(m_audioState, ep.globalId, stamp);
            AudioMixer::AudioTileMutationPacket mut{};
            mut.entityKind = "outputRoute";
            mut.entityId = ep.globalId;
            mut.volume = 0;
            mut.preMuteVolume = 0;
            mut.muted = true;
            mut.enabled = false;
            mut.routedHostIds = std::vector<std::string>{};
            mut.lamportSeq = stamp.lamportSeq;
            mut.writerHostId = stamp.writerHostId;
            SendAudioTileMutationToPeer(mut);
            routingChanged = true;
            MiDisplay::AppLogger::Shared().Info(
                "[Audio] deactivated inactive topology DisplaySpeaker endpoint=" + ep.globalId
                    + " (shared amp hardware mute suppressed)",
                MiDisplay::LogCategory::App);
        }
    }

    // 3. 消费 10s 路由承接窗口（立即生效或在热插拔上线绑定到目标 endpointKey 时承接）
    auto consumed = m_monitorAudioTransfers.TryConsumeForCatalog(
        m_audioState,
        catalog,
        localHostId,
        nowMs,
        [this]() { return NextAudioStamp(); });
    for (auto& mut : consumed.mutations)
    {
        mut.muted = (!mut.routedHostIds.has_value() || mut.routedHostIds->empty());
        mut.enabled = !mut.muted;
        SendAudioTileMutationToPeer(mut);
        routingChanged = true;
    }
    if (consumed.newFocusedOutputId.has_value() && !consumed.newFocusedOutputId->empty())
    {
        std::string const sanitized = Config::SanitizeAudioFocusedOutputId(*consumed.newFocusedOutputId);
        if (!sanitized.empty() && sanitized != m_audioFocusedOutputId)
        {
            m_audioFocusedOutputId = sanitized;
            Config::SetAudioFocusedOutputId(m_audioFocusedOutputId);
        }
    }

    std::string topoVisSig;
    topoVisSig.reserve(proj.byGlobalId.size() * 48u);
    for (auto const& [gid, dec] : proj.byGlobalId)
    {
        topoVisSig.append(gid);
        topoVisSig.push_back(':');
        topoVisSig.push_back(dec.isVisible ? '1' : '0');
        topoVisSig.push_back(dec.isInactiveSharedOrOffDisplay ? '1' : '0');
        topoVisSig.push_back((dec.belongsToSharedPhysicalMonitor && dec.isInactiveSharedOrOffDisplay) ? '1' : '0');
        topoVisSig.push_back(';');
    }

    bool const topoActiveChanged = (m_lastTopoActiveEndpointByMonitor != proj.activeEndpointKeyByMonitor);
    bool const topoVisibilityChanged = (m_lastTopoAudioVisibilitySig != topoVisSig);
    m_lastTopoActiveEndpointByMonitor = proj.activeEndpointKeyByMonitor;
    m_lastTopoAudioVisibilitySig = std::move(topoVisSig);

    if ((routingChanged || topoActiveChanged || topoVisibilityChanged) && m_audioEngine)
    {
        SyncAudioMixerRoutingAndHardware();
    }
}

void AppState::SyncAudioMixerRoutingAndHardware()
{
    if (!m_audioEngine) return;

    std::string const localHostId = LocalAudioHostId();
    auto const onlineHostIds = OnlineAudioHostIds();
    int localHostVol = 100;
    bool localHostMuted = false;
    if (auto it = m_audioState.hostSources.find(localHostId); it != m_audioState.hostSources.end())
    {
        localHostVol = it->second.volume;
        localHostMuted = it->second.muted;
    }

    auto const catalog = BuildCombinedAudioCatalog();
    auto const resolvedTopo = BuildResolvedPhysicalTopology();
    auto const topoAudioProj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(catalog, resolvedTopo);

    std::vector<AudioMixer::AudioEndpointDescriptor> remoteEndpoints;
    std::vector<AudioMixer::AudioEndpointDescriptor> localOutputBindings;
    std::vector<std::string> blockedDisplayHardwareMuteIds;
    for (auto const& d : catalog)
    {
        if (d.hostId != localHostId)
        {
            remoteEndpoints.push_back(d);
        }
        else if (!d.isInput)
        {
            localOutputBindings.push_back(d);
            if (topoAudioProj.ShouldBlockDisplayHardwareMute(d.globalId))
            {
                blockedDisplayHardwareMuteIds.push_back(d.globalId);
            }
        }
    }

    // 先由引擎执行异步路由对账并同步原地外接屏绑定元数据（确保 EvaluateThreeLevelSilenceWin32 读到非空 linkedDisplayKey
    // 以及共享非活跃显示器禁静音守卫清单，且绝不阻塞 Tray 线程）
    bool const isWired = (m_peerState.activeLocalTransport == PeerLink::TransportKind::Wired
        || m_peerState.activeIsLinkLocal);
    m_audioEngine->ApplyDesiredRouting(
        m_audioState,
        remoteEndpoints,
        m_remoteAudioSubscriptions,
        m_autoSpeakerAecEnabled,
        isWired,
        localOutputBindings,
        blockedDisplayHardwareMuteIds);

    std::string const defaultRenderUid = m_audioEngine->GetDefaultRenderPlatformUid();

    auto writeHwVolumeIfDirty = [&](AudioMixer::AudioEndpointDescriptor const& ep, int targetVol, bool targetMuted) {
        AudioMixer::CoalescedRoutingCoordinator::HwVolumeRequest const req{
            std::clamp(targetVol, 0, 100),
            targetMuted
        };
        auto it = m_lastRequestedHwVolumeByUid.find(ep.platformUid);
        if (it != m_lastRequestedHwVolumeByUid.end() && it->second == req)
        {
            return;
        }
        m_lastRequestedHwVolumeByUid[ep.platformUid] = req;
        m_audioEngine->SetEndpointHardwareVolume(ep.globalId, req.volume0To100, req.muted);
    };

    for (auto const& d : catalog)
    {
        if (d.hostId != localHostId || d.isInput || !d.isOnline) continue;

        // 铁律：非活跃（已切走）共享显示器端点绝不下发 BLE/ADB 或 DDC 硬件音量/静音！
        if (topoAudioProj.IsEndpointInactive(d.globalId)
            || topoAudioProj.ShouldBlockDisplayHardwareMute(d.globalId))
        {
            continue;
        }

        auto stIt = m_audioState.outputDevices.find(d.globalId);
        int const outVol = (stIt != m_audioState.outputDevices.end()) ? stIt->second.volume : 50;
        bool const outMuted = (stIt != m_audioState.outputDevices.end()) ? stIt->second.muted : false;
        auto const routedHosts = AudioMixer::StateReducer::ResolveEffectiveRoutedHosts(
            m_audioState, d.globalId, onlineHostIds);
        bool const isDefaultRender = (!defaultRenderUid.empty() && d.platformUid == defaultRenderUid);

        // 防社死门控：effectiveRoutedHosts 为空时绝不主动解除硬件静音或下发未静音音量
        if (routedHosts.empty())
        {
            if (isDefaultRender)
            {
                m_lastRequestedHwVolumeByUid.erase(d.platformUid);
            }
            continue;
        }

        bool const routesLocal = std::find(routedHosts.begin(), routedHosts.end(), localHostId) != routedHosts.end();
        bool hasActiveRemoteOnOut = false;
        for (auto const& hid : routedHosts)
        {
            if (hid == localHostId) continue;
            auto hIt = m_audioState.hostSources.find(hid);
            bool const hMuted = (hIt != m_audioState.hostSources.end() && hIt->second.muted);
            int const hVol = (hIt != m_audioState.hostSources.end()) ? hIt->second.volume : 100;
            if (!hMuted && hVol > 0)
            {
                hasActiveRemoteOnOut = true;
                break;
            }
        }

        bool const hasActiveLocalOnOut = routesLocal && !localHostMuted && (localHostVol > 0);
        bool const hasAnyActiveSourceOnOut = hasActiveLocalOnOut || hasActiveRemoteOnOut;

        // 严格执行乘法级联硬件/数字防双重衰减拆分：
        // 仅以引擎真实状态判断默认输出是否走软件/Rust 本地源增益；若为纯本机直出（含 PureSoftwareDigital 默认屏），
        // 交由 OS IAudioEndpointVolume 或显示器 BLE/DDC 精准承担音量控制，避免满幅失控或 localHostVol² 二次衰减。
        auto const split = AudioMixer::ComputeCascadeGainSplit(
            localHostVol, localHostMuted, outVol, outMuted, d.gainMode);
        bool const defaultLocalUsesSoftwareGain = m_audioEngine->IsDefaultOutputSoftwareLocalGainActive();
        int const hwTargetPercent = isDefaultRender
            ? AudioMixer::ComputeWindowsDefaultHardwareTargetPercent(
                localHostVol,
                localHostMuted,
                outVol,
                outMuted,
                d.gainMode,
                routesLocal,
                hasActiveRemoteOnOut,
                defaultLocalUsesSoftwareGain)
            : split.hardwareTargetPercent;

        if (d.gainMode == AudioMixer::OutputGainControlMode::SmartMonitorBleAdb
            || d.gainMode == AudioMixer::OutputGainControlMode::DdcHardwareVcp62)
        {
            if (d.linkedDisplayKey.has_value())
            {
                for (auto const& entry : m_monitors)
                {
                    if (!entry || entry->profile.id != *d.linkedDisplayKey) continue;
                    if (d.gainMode == AudioMixer::OutputGainControlMode::SmartMonitorBleAdb)
                    {
                        int const maxV = std::max(1, static_cast<int>(std::lround(entry->volumeMax)));
                        int const scaled = std::clamp(
                            static_cast<int>(std::lround(static_cast<double>(hwTargetPercent) / 100.0 * maxV)),
                            0, maxV);
                        if (split.hardwareMuted)
                        {
                            if (!entry->muted)
                            {
                                ToggleMuteForEntry(entry);
                            }
                        }
                        else if (scaled > 0)
                        {
                            // 利用 Android BLE VOLUME 自动解静音，避免与 ToggleMute 翻转竞争；
                            // BLE 原生具备 bleVolumeInFlight + pendingBleVolume 单飞最新值合并，传 0ms 立即下发，
                            // ADB 传 30ms 短合并，彻底消除拖动期间被 60ms 尾防抖无限取消的问题。
                            if (entry->muted || static_cast<int>(std::lround(entry->volume)) != scaled)
                            {
                                bool const primaryIsBle = entry->selection.primary.has_value()
                                    && (*entry->selection.primary == BleProtocol::TransportKind::Bluetooth);
                                auto const smartDebounce = primaryIsBle
                                    ? std::chrono::milliseconds(0)
                                    : std::chrono::milliseconds(30);
                                ApplyVolumeForEntry(entry, scaled, smartDebounce);
                            }
                        }
                        else if (entry->muted)
                        {
                            ToggleMuteForEntry(entry);
                        }
                    }
                    else
                    {
                        if (entry->muted != split.hardwareMuted)
                        {
                            ToggleMuteForEntry(entry);
                        }
                        if (!split.hardwareMuted && static_cast<int>(std::lround(entry->volume)) != hwTargetPercent)
                        {
                            // 50ms 命中 DDC 90ms 领先+节流快路径，拖动期间持续即时生效
                            ApplyVolumeForEntry(entry, hwTargetPercent, std::chrono::milliseconds(50));
                        }
                    }
                    break;
                }
            }
            // 外接显示器端点（BLE/ADB/DDC）自身硬件功放承担音量控制，必须确保 Windows OS 端点本身未静音且满幅 100%，
            // 杜绝系统音量合成器残留静音或非满幅音量导致无声或 OS_vol * BLE/DDC_vol 双重衰减。
            if (isDefaultRender)
            {
                bool const defaultRoutedLocal = !outMuted && routesLocal;
                bool const defaultHasActiveRemote = !outMuted && hasActiveRemoteOnOut;
                bool const localHostEffectivelySilent = localHostMuted || (localHostVol <= 0);
                bool const engineSilencesDefault = !defaultHasActiveRemote && (!defaultRoutedLocal || localHostEffectivelySilent);
                if (engineSilencesDefault)
                {
                    m_lastRequestedHwVolumeByUid.erase(d.platformUid);
                }
                else
                {
                    writeHwVolumeIfDirty(d, 100, false);
                }
            }
            else if (!outMuted && hasAnyActiveSourceOnOut)
            {
                writeHwVolumeIfDirty(d, 100, false);
            }
        }
        else if (d.gainMode == AudioMixer::OutputGainControlMode::PureSoftwareDigital)
        {
            if (isDefaultRender)
            {
                bool const defaultRoutedLocal = !outMuted && routesLocal;
                bool const defaultHasActiveRemote = !outMuted && hasActiveRemoteOnOut;
                bool const localHostEffectivelySilent = localHostMuted || (localHostVol <= 0);
                bool const engineSilencesDefault = !defaultHasActiveRemote && (!defaultRoutedLocal || localHostEffectivelySilent);
                if (engineSilencesDefault)
                {
                    m_lastRequestedHwVolumeByUid.erase(d.platformUid);
                }
                else
                {
                    writeHwVolumeIfDirty(d, hwTargetPercent, false);
                }
            }
            else if (!outMuted && hasAnyActiveSourceOnOut)
            {
                // 非默认纯软件数字增益 HDMI/DP 显示器输出：显式解除 Windows OS 端点主静音并置满 100%，
                // 具体用户音量由软件数字增益精确控制。
                writeHwVolumeIfDirty(d, 100, false);
            }
        }
        else if (d.gainMode == AudioMixer::OutputGainControlMode::OsEndpointHardware)
        {
            if (isDefaultRender)
            {
                // 系统默认渲染端点的静音态由 AudioMixerEngine 独占权威管理；
                // 仅当默认输出处于纯硬件直通本机音（未启用软件本地增益）时按 round(localVol * outVol / 100) 写入硬件音量。
                bool const defaultRoutedLocal = !outMuted && routesLocal;
                bool const defaultHasActiveRemote = !outMuted && hasActiveRemoteOnOut;
                bool const localHostEffectivelySilent = localHostMuted || (localHostVol <= 0);
                bool const engineSilencesDefault = !defaultHasActiveRemote && (!defaultRoutedLocal || localHostEffectivelySilent);
                if (engineSilencesDefault)
                {
                    m_lastRequestedHwVolumeByUid.erase(d.platformUid);
                }
                else
                {
                    writeHwVolumeIfDirty(d, hwTargetPercent, false);
                }
            }
            else if (!split.hardwareMuted)
            {
                writeHwVolumeIfDirty(d, split.hardwareTargetPercent, false);
            }
        }
    }

    // M5-1.2: 彻底废除 RC-4 物理麦 OS 硬件静音（永远传 muted=false，闭麦仅走纯软件零帧门控）；
    // 仅当当前激活的本机物理麦存在有效接收方（含本机接收、对端 0x45 订阅或 micReceivers 路由）时异步下发输入音量。
    if (m_audioState.activeMicGlobalId.has_value() && !m_audioState.activeMicGlobalId->empty())
    {
        for (auto const& d : catalog)
        {
            if (!d.isInput || !d.isOnline || d.hostId != localHostId) continue;
            if (d.globalId != *m_audioState.activeMicGlobalId) continue;

            int micVol = AudioMixer::kDefaultMicRestoreVolume;
            bool micMuted = false;
            if (auto mIt = m_audioState.micStates.find(d.globalId); mIt != m_audioState.micStates.end())
            {
                micVol = std::clamp(mIt->second.volume, 0, 100);
                micMuted = mIt->second.muted;
            }
            bool const localReceivesMic = AudioMixer::ResolveMicReceiveEnabled(m_audioState.micReceivers, localHostId);
            bool anyPeerWantsActiveMic = false;
            for (auto const& [pid, sub] : m_remoteAudioSubscriptions)
            {
                (void)pid;
                if (sub.wantActiveMic)
                {
                    anyPeerWantsActiveMic = true;
                    break;
                }
            }
            if (!anyPeerWantsActiveMic && m_peerState.controlConnected && !m_peerState.peerHostId.empty())
            {
                if (AudioMixer::ResolveMicReceiveEnabled(m_audioState.micReceivers, m_peerState.peerHostId))
                {
                    anyPeerWantsActiveMic = true;
                }
            }
            if (localReceivesMic || anyPeerWantsActiveMic)
            {
                bool const hardwareInputMuted = AudioMixer::ComputeMicHardwareMutePolicy(
                    micMuted, localReceivesMic, anyPeerWantsActiveMic);
                writeHwVolumeIfDirty(d, micVol, hardwareInputMuted);
            }
            break;
        }
    }

    // 激活麦变为本机/静音/无路由时清零远端缓存电平，并在停采/静音边沿立即补发 1 帧 0x46 归零包
    {
        auto const liveMic = EvaluateActiveMicLiveState();
        if (!liveMic.activeOnline || liveMic.isLocal || liveMic.muted || !liveMic.hasEffectiveRoute)
        {
            m_remoteActiveMicLevelPermille.store(0u, std::memory_order_relaxed);
        }
        if ((!liveMic.activeOnline || !liveMic.isLocal || liveMic.muted || !liveMic.hasEffectiveRoute)
            && m_lastSentMicLevelPermille != 0u)
        {
            TickAudioMicLevelSync();
        }
    }

    SendAudioStreamSubscriptionToPeer();
}

void AppState::HandleAudioMixerCommand(TrayProtocol::AudioMixerCommandPayload const& payload)
{
    std::string const targetId(payload.targetId);
    std::string const secondaryId(payload.secondaryId);

    if (payload.op == TrayProtocol::AudioUiOp::SelectFocusedOutput)
    {
        m_audioFocusedOutputId = Config::SanitizeAudioFocusedOutputId(targetId);
        Config::SetAudioFocusedOutputId(m_audioFocusedOutputId);
        Notify();
        return;
    }

    if (payload.op == TrayProtocol::AudioUiOp::SelectFocusedMic)
    {
        if (targetId != m_focusedMicGlobalId)
        {
            m_audioMicHint.clear();
        }
        m_focusedMicGlobalId = targetId;
        Notify();
        return;
    }

    auto collectMasterTargets = [&]() -> std::pair<std::vector<std::string>, std::string> {
        auto const combinedCatalog = BuildCombinedAudioCatalog();
        auto const onlineHostIds = OnlineAudioHostIds();
        std::string const localHostId = LocalAudioHostId();
        std::string const defaultRenderUid = m_audioEngine
            ? m_audioEngine->GetDefaultRenderPlatformUid()
            : std::string{};

        auto const resolvedTopo = BuildResolvedPhysicalTopology();
        auto const topoAudioProj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(combinedCatalog, resolvedTopo);
        std::vector<AudioMixer::AudioEndpointDescriptor> onlineOutputs;
        onlineOutputs.reserve(combinedCatalog.size());
        for (auto const& d : combinedCatalog)
        {
            if (d.isInput || !d.isOnline || d.isSuspendedByDisconnect) continue;
            if (!topoAudioProj.IsEndpointVisible(d.globalId)) continue;
            onlineOutputs.push_back(d);
        }
        AudioMixer::SortEndpointsByPhysicalHostStable(onlineOutputs, localHostId);

        std::vector<std::string> routedLive;
        std::vector<std::string> routedAll;
        std::string focusedValidId;
        std::string defaultLocalId;
        std::string firstLocalId;
        for (auto const& d : onlineOutputs)
        {
            auto const routed = AudioMixer::StateReducer::ResolveEffectiveRoutedHosts(
                m_audioState, d.globalId, onlineHostIds);
            if (!routed.empty())
            {
                routedAll.push_back(d.globalId);
                auto stIt = m_audioState.outputDevices.find(d.globalId);
                bool const isMuted = (stIt != m_audioState.outputDevices.end()) && stIt->second.muted;
                if (!isMuted)
                {
                    routedLive.push_back(d.globalId);
                }
            }
            if (!m_audioFocusedOutputId.empty() && d.globalId == m_audioFocusedOutputId)
            {
                focusedValidId = d.globalId;
            }
            if (defaultLocalId.empty() && d.hostId == localHostId && !defaultRenderUid.empty() && d.platformUid == defaultRenderUid)
            {
                defaultLocalId = d.globalId;
            }
            if (firstLocalId.empty() && d.hostId == localHostId)
            {
                firstLocalId = d.globalId;
            }
        }

        std::vector<std::string> targetRouted = !routedLive.empty()
            ? std::move(routedLive)
            : std::move(routedAll);
        std::string fallbackId = !focusedValidId.empty()
            ? focusedValidId
            : (!defaultLocalId.empty()
                ? defaultLocalId
                : (!firstLocalId.empty()
                    ? firstLocalId
                    : (onlineOutputs.empty() ? std::string{} : onlineOutputs.front().globalId)));
        return { std::move(targetRouted), std::move(fallbackId) };
    };

    auto currentOutputVolume = [&](std::string const& gid) -> int {
        auto it = m_audioState.outputDevices.find(gid);
        return (it != m_audioState.outputDevices.end()) ? std::clamp(it->second.volume, 0, 100) : 50;
    };

    if (payload.op == TrayProtocol::AudioUiOp::BeginMasterOutputDrag)
    {
        auto const [routedOutputs, fallbackId] = collectMasterTargets();
        m_masterDragStartVolumes.clear();
        if (!routedOutputs.empty())
        {
            for (auto const& gid : routedOutputs)
            {
                m_masterDragStartVolumes[gid] = currentOutputVolume(gid);
            }
        }
        else if (!fallbackId.empty())
        {
            m_masterDragStartVolumes[fallbackId] = currentOutputVolume(fallbackId);
        }
        return;
    }

    auto const stamp = NextAudioStamp();
    AudioMixer::AudioTileMutationPacket mut{};
    mut.lamportSeq = stamp.lamportSeq;
    mut.writerHostId = stamp.writerHostId;
    std::optional<AudioMixer::AudioTileMutationPacket> extraTileMut;
    bool sendFullSync = false;
    bool sendTileMut = false;
    bool skipRoutingSync = false;
    std::optional<AudioMixer::SliderHudControlKind> hudControlKind;
    std::string hudControlEntityId;
    bool hudForceImmediate = false;

    switch (payload.op)
    {
    case TrayProtocol::AudioUiOp::SelectActiveMic:
        if (!targetId.empty())
        {
            ArmBluetoothMicTransitionGuardIfNeeded(targetId);
            AudioMixer::StateReducer::SelectActiveMic(m_audioState, targetId, stamp);
            m_focusedMicGlobalId = targetId;
            sendFullSync = true;
        }
        break;
    case TrayProtocol::AudioUiOp::ToggleMicMute:
    {
        std::string const micId = !targetId.empty()
            ? targetId
            : m_audioState.activeMicGlobalId.value_or(std::string{});
        if (!micId.empty())
        {
            bool const isActiveMic = m_audioState.activeMicGlobalId.has_value()
                && (*m_audioState.activeMicGlobalId == micId);
            bool hasRoute = false;
            for (auto const& [hid, enabled] : m_audioState.micReceivers)
            {
                (void)hid;
                if (enabled)
                {
                    hasRoute = true;
                    break;
                }
            }
            if (isActiveMic && hasRoute)
            {
                ArmBluetoothMicTransitionGuardIfNeeded(micId);
            }
            auto const& st = AudioMixer::StateReducer::ToggleMicPresetMute(m_audioState, micId, stamp);
            mut.entityKind = "mic";
            mut.entityId = micId;
            mut.volume = st.volume;
            mut.preMuteVolume = st.preMuteVolume;
            mut.muted = st.muted;
            sendTileMut = true;
            if (!isActiveMic || !hasRoute)
            {
                skipRoutingSync = true;
            }
            else if (st.muted)
            {
                m_remoteActiveMicLevelPermille.store(0u, std::memory_order_relaxed);
            }
        }
        else
        {
            skipRoutingSync = true;
        }
        break;
    }
    case TrayProtocol::AudioUiOp::SetMicVolume:
    {
        std::string const micId = !targetId.empty()
            ? targetId
            : m_audioState.activeMicGlobalId.value_or(std::string{});
        if (!micId.empty())
        {
            auto const& st = AudioMixer::StateReducer::SetMicPresetVolume(m_audioState, micId, payload.value, stamp);
            mut.entityKind = "mic";
            mut.entityId = micId;
            mut.volume = st.volume;
            mut.preMuteVolume = st.preMuteVolume;
            mut.muted = st.muted;
            sendTileMut = true;
            bool const isActiveMic = m_audioState.activeMicGlobalId.has_value()
                && (*m_audioState.activeMicGlobalId == micId);
            bool hasRoute = false;
            for (auto const& [hid, enabled] : m_audioState.micReceivers)
            {
                (void)hid;
                if (enabled)
                {
                    hasRoute = true;
                    break;
                }
            }
            if (!isActiveMic || !hasRoute)
            {
                skipRoutingSync = true;
            }
        }
        else
        {
            skipRoutingSync = true;
        }
        break;
    }
    case TrayProtocol::AudioUiOp::ToggleMicReceiver:
    {
        std::string micId;
        std::string hostId;
        if (secondaryId.empty())
        {
            hostId = targetId;
            micId = m_audioState.activeMicGlobalId.value_or(std::string{});
        }
        else
        {
            micId = !targetId.empty() ? targetId : m_audioState.activeMicGlobalId.value_or(std::string{});
            hostId = secondaryId;
        }
        if (!micId.empty() && !hostId.empty())
        {
            auto const catalog = BuildCombinedAudioCatalog();
            AudioMixer::AudioEndpointDescriptor const* micDesc = nullptr;
            for (auto const& d : catalog)
            {
                if (d.isInput && d.isOnline && d.globalId == micId)
                {
                    micDesc = &d;
                    break;
                }
            }
            if (!micDesc)
            {
                skipRoutingSync = true;
                break;
            }
            std::string const localHostId = LocalAudioHostId();
            bool const isRemoteMic = (micDesc->hostId != localHostId);
            bool const isTargetLocal = (hostId == localHostId);
            bool const isEnabling = !m_audioState.activeMicGlobalId.has_value()
                || (*m_audioState.activeMicGlobalId != micId)
                || !AudioMixer::ResolveMicReceiveEnabled(m_audioState.micReceivers, hostId);
            bool const hasVirtualMic = m_audioEngine && m_audioEngine->HasVirtualMicSink();
            if (isTargetLocal && isRemoteMic && isEnabling && !hasVirtualMic)
            {
                m_focusedMicGlobalId = micId;
                m_audioMicHint = "需安装 VB-Cable 虚拟声卡";
                MiDisplay::AppLogger::Shared().Warn(
                    "[Audio] rejected local Windows receiver for remote mic (" + micId
                        + "): VB-Cable virtual mic driver not installed",
                    MiDisplay::LogCategory::App);
                Notify();
                return;
            }
            m_audioMicHint.clear();
            if (m_audioState.activeMicGlobalId.has_value() && *m_audioState.activeMicGlobalId != micId)
            {
                ArmBluetoothMicTransitionGuardIfNeeded(*m_audioState.activeMicGlobalId);
            }
            ArmBluetoothMicTransitionGuardIfNeeded(micId);
            AudioMixer::StateReducer::ActivateMicRoute(m_audioState, micId, hostId, stamp);
            m_focusedMicGlobalId = micId;
            if (!m_audioState.activeMicGlobalId.has_value())
            {
                m_remoteActiveMicLevelPermille.store(0u, std::memory_order_relaxed);
            }
            sendFullSync = true;
        }
        else
        {
            skipRoutingSync = true;
        }
        break;
    }
    case TrayProtocol::AudioUiOp::ToggleHostMute:
        if (!targetId.empty())
        {
            auto const& st = AudioMixer::StateReducer::ToggleHostMute(m_audioState, targetId, stamp);
            mut.entityKind = "host";
            mut.entityId = targetId;
            mut.volume = st.volume;
            mut.preMuteVolume = st.preMuteVolume;
            mut.muted = st.muted;
            sendTileMut = true;
            hudControlKind = AudioMixer::SliderHudControlKind::HostControl;
            hudControlEntityId = targetId;
            hudForceImmediate = true;
        }
        break;
    case TrayProtocol::AudioUiOp::SetHostVolume:
        if (!targetId.empty())
        {
            auto const& st = AudioMixer::StateReducer::SetHostVolume(m_audioState, targetId, payload.value, stamp);
            mut.entityKind = "host";
            mut.entityId = targetId;
            mut.volume = st.volume;
            mut.preMuteVolume = st.preMuteVolume;
            mut.muted = st.muted;
            sendTileMut = true;
            hudControlKind = AudioMixer::SliderHudControlKind::HostControl;
            hudControlEntityId = targetId;
            hudForceImmediate = false;
        }
        break;
    case TrayProtocol::AudioUiOp::ToggleOutputMute:
        if (!targetId.empty())
        {
            AudioMixer::StateReducer::ToggleOutputMute(m_audioState, targetId, stamp);
            auto const& st = m_audioState.outputDevices[targetId];
            mut.entityKind = "output";
            mut.entityId = targetId;
            mut.volume = st.volume;
            mut.preMuteVolume = st.preMuteVolume;
            mut.muted = st.muted;
            sendTileMut = true;
            hudControlKind = AudioMixer::SliderHudControlKind::OutputControl;
            hudControlEntityId = targetId;
            hudForceImmediate = true;
        }
        break;
    case TrayProtocol::AudioUiOp::SetOutputVolume:
        if (!targetId.empty())
        {
            auto& st = m_audioState.outputDevices[targetId];
            AudioMixer::StateReducer::SetVolume(st, payload.value, stamp);
            mut.entityKind = "output";
            mut.entityId = targetId;
            mut.volume = st.volume;
            mut.preMuteVolume = st.preMuteVolume;
            mut.muted = st.muted;
            sendTileMut = true;
            hudControlKind = AudioMixer::SliderHudControlKind::OutputControl;
            hudControlEntityId = targetId;
            hudForceImmediate = false;
        }
        break;
    case TrayProtocol::AudioUiOp::ToggleOutputHostRoute:
        if (!targetId.empty() && !secondaryId.empty())
        {
            std::string const focusedId = Config::SanitizeAudioFocusedOutputId(targetId);
            if (!focusedId.empty() && focusedId != m_audioFocusedOutputId)
            {
                m_audioFocusedOutputId = focusedId;
                Config::SetAudioFocusedOutputId(m_audioFocusedOutputId);
            }
            auto const onlineHostIds = OnlineAudioHostIds();
            auto const cleanHostVec = AudioMixer::NormalizeRoutedHostIds({ secondaryId });
            std::string const cleanHostId = cleanHostVec.empty() ? std::string{} : cleanHostVec[0];
            auto const prevEffective = AudioMixer::StateReducer::ResolveEffectiveRoutedHosts(
                m_audioState, targetId, onlineHostIds);
            bool const wasConnected = !cleanHostId.empty()
                && (std::find(prevEffective.begin(), prevEffective.end(), cleanHostId) != prevEffective.end());

            auto const nextHosts = AudioMixer::StateReducer::ToggleOutputHostRoute(
                m_audioState, targetId, secondaryId, stamp);

            auto const nextEffective = AudioMixer::StateReducer::ResolveEffectiveRoutedHosts(
                m_audioState, targetId, onlineHostIds);
            bool const nowConnected = !cleanHostId.empty()
                && (std::find(nextEffective.begin(), nextEffective.end(), cleanHostId) != nextEffective.end());
            if (!wasConnected && nowConnected)
            {
                auto const catalog = BuildCombinedAudioCatalog();
                if (auto unmutedOut = AudioMixer::StateReducer::UnmuteOutputOnRouteConnectIfNeeded(
                        m_audioState, catalog, targetId, NextAudioStamp()))
                {
                    AudioMixer::AudioTileMutationPacket unmuteMut{};
                    unmuteMut.entityKind = "output";
                    unmuteMut.entityId = targetId;
                    unmuteMut.volume = unmutedOut->volume;
                    unmuteMut.preMuteVolume = unmutedOut->preMuteVolume;
                    unmuteMut.muted = unmutedOut->muted;
                    unmuteMut.lamportSeq = unmutedOut->stamp.lamportSeq;
                    unmuteMut.writerHostId = unmutedOut->stamp.writerHostId;
                    extraTileMut = std::move(unmuteMut);
                }
            }

            mut.entityKind = "outputRoute";
            mut.entityId = targetId;
            mut.volume = 0;
            mut.preMuteVolume = 0;
            mut.muted = nextHosts.empty();
            mut.enabled = !nextHosts.empty();
            mut.routedHostIds = nextHosts;
            sendTileMut = true;
        }
        break;
    case TrayProtocol::AudioUiOp::SetOutputHostRoute:
        if (!targetId.empty() && !secondaryId.empty())
        {
            std::string const focusedId = Config::SanitizeAudioFocusedOutputId(targetId);
            if (!focusedId.empty() && focusedId != m_audioFocusedOutputId)
            {
                m_audioFocusedOutputId = focusedId;
                Config::SetAudioFocusedOutputId(m_audioFocusedOutputId);
            }
            bool const connect = (payload.value != 0);
            auto const onlineHostIds = OnlineAudioHostIds();
            auto const cleanHostVec = AudioMixer::NormalizeRoutedHostIds({ secondaryId });
            std::string const cleanHostId = cleanHostVec.empty() ? std::string{} : cleanHostVec[0];

            auto const nextHosts = AudioMixer::StateReducer::SetOutputHostRoute(
                m_audioState, targetId, secondaryId, connect, stamp);

            auto const nextEffective = AudioMixer::StateReducer::ResolveEffectiveRoutedHosts(
                m_audioState, targetId, onlineHostIds);
            bool const nowConnected = !cleanHostId.empty()
                && (std::find(nextEffective.begin(), nextEffective.end(), cleanHostId) != nextEffective.end());
            if (connect && nowConnected)
            {
                auto const catalog = BuildCombinedAudioCatalog();
                if (auto unmutedOut = AudioMixer::StateReducer::UnmuteOutputOnRouteConnectIfNeeded(
                        m_audioState, catalog, targetId, NextAudioStamp()))
                {
                    AudioMixer::AudioTileMutationPacket unmuteMut{};
                    unmuteMut.entityKind = "output";
                    unmuteMut.entityId = targetId;
                    unmuteMut.volume = unmutedOut->volume;
                    unmuteMut.preMuteVolume = unmutedOut->preMuteVolume;
                    unmuteMut.muted = unmutedOut->muted;
                    unmuteMut.lamportSeq = unmutedOut->stamp.lamportSeq;
                    unmuteMut.writerHostId = unmutedOut->stamp.writerHostId;
                    extraTileMut = std::move(unmuteMut);
                }
            }

            mut.entityKind = "outputRoute";
            mut.entityId = targetId;
            mut.volume = 0;
            mut.preMuteVolume = 0;
            mut.muted = nextHosts.empty();
            mut.enabled = !nextHosts.empty();
            mut.routedHostIds = nextHosts;
            sendTileMut = true;
        }
        break;
    case TrayProtocol::AudioUiOp::DisconnectAllOutputRoutes:
        if (!targetId.empty())
        {
            std::string const focusedId = Config::SanitizeAudioFocusedOutputId(targetId);
            if (!focusedId.empty() && focusedId != m_audioFocusedOutputId)
            {
                m_audioFocusedOutputId = focusedId;
                Config::SetAudioFocusedOutputId(m_audioFocusedOutputId);
            }
            AudioMixer::StateReducer::DisconnectAllOutputRoutes(m_audioState, targetId, stamp);
            mut.entityKind = "outputRoute";
            mut.entityId = targetId;
            mut.volume = 0;
            mut.preMuteVolume = 0;
            mut.muted = true;
            mut.enabled = false;
            mut.routedHostIds = std::vector<std::string>{};
            sendTileMut = true;
        }
        break;
    case TrayProtocol::AudioUiOp::SelectFocusedOutput:
    case TrayProtocol::AudioUiOp::SelectFocusedMic:
    case TrayProtocol::AudioUiOp::BeginMasterOutputDrag:
        break;
    case TrayProtocol::AudioUiOp::SetMasterOutputVolume:
    {
        int const targetVol = std::clamp(payload.value, 0, 100);
        auto const [routedOutputs, fallbackId] = collectMasterTargets();
        if (routedOutputs.size() == 1u)
        {
            std::string const& gid = routedOutputs[0];
            auto& st = m_audioState.outputDevices[gid];
            st.volume = targetVol;
            if (targetVol > 0) st.preMuteVolume = targetVol;
            st.muted = false;
            st.stamp = stamp;
            mut.entityKind = "output";
            mut.entityId = gid;
            mut.volume = st.volume;
            mut.preMuteVolume = st.preMuteVolume;
            mut.muted = st.muted;
            sendTileMut = true;
        }
        else if (routedOutputs.size() > 1u)
        {
            bool hasFullSnapshot = !m_masterDragStartVolumes.empty();
            if (hasFullSnapshot)
            {
                for (auto const& gid : routedOutputs)
                {
                    if (m_masterDragStartVolumes.find(gid) == m_masterDragStartVolumes.end())
                    {
                        hasFullSnapshot = false;
                        break;
                    }
                }
            }
            std::vector<int> baselines;
            baselines.reserve(routedOutputs.size());
            for (auto const& gid : routedOutputs)
            {
                baselines.push_back(hasFullSnapshot ? m_masterDragStartVolumes[gid] : currentOutputVolume(gid));
            }
            auto const nextVols = AudioMixer::ComputeProportionalMasterTargets(baselines, targetVol);
            for (size_t i = 0u; i < routedOutputs.size() && i < nextVols.size(); ++i)
            {
                auto& st = m_audioState.outputDevices[routedOutputs[i]];
                int const v = std::clamp(nextVols[i], 0, 100);
                st.volume = v;
                if (v > 0) st.preMuteVolume = v;
                st.muted = false;
                st.stamp = stamp;
            }
            sendFullSync = true;
        }
        else if (!fallbackId.empty())
        {
            auto& st = m_audioState.outputDevices[fallbackId];
            st.volume = targetVol;
            if (targetVol > 0) st.preMuteVolume = targetVol;
            st.muted = false;
            st.stamp = stamp;
            mut.entityKind = "output";
            mut.entityId = fallbackId;
            mut.volume = st.volume;
            mut.preMuteVolume = st.preMuteVolume;
            mut.muted = st.muted;
            sendTileMut = true;
        }
        if (!payload.isPreview)
        {
            m_masterDragStartVolumes.clear();
        }
        hudControlKind = AudioMixer::SliderHudControlKind::CollapsedMasterControl;
        hudForceImmediate = false;
        break;
    }
    case TrayProtocol::AudioUiOp::ToggleMasterOutputMute:
    {
        m_masterDragStartVolumes.clear();
        hudControlKind = AudioMixer::SliderHudControlKind::CollapsedMasterControl;
        hudForceImmediate = true;
        auto const [routedOutputs, fallbackId] = collectMasterTargets();
        if (!routedOutputs.empty())
        {
            bool anyUnmuted = false;
            for (auto const& gid : routedOutputs)
            {
                auto it = m_audioState.outputDevices.find(gid);
                bool const isMuted = (it != m_audioState.outputDevices.end()) && it->second.muted;
                if (!isMuted)
                {
                    anyUnmuted = true;
                    break;
                }
            }
            bool const targetMute = anyUnmuted;
            for (auto const& gid : routedOutputs)
            {
                auto& st = m_audioState.outputDevices[gid];
                if (targetMute)
                {
                    if (st.volume > 0) st.preMuteVolume = st.volume;
                    st.muted = true;
                }
                else
                {
                    st.muted = false;
                    if (st.volume <= 0)
                    {
                        st.volume = (st.preMuteVolume > 0) ? st.preMuteVolume : AudioMixer::kDefaultOutputRestoreVolume;
                    }
                }
                st.stamp = stamp;
            }
            if (routedOutputs.size() == 1u)
            {
                auto const& st = m_audioState.outputDevices[routedOutputs[0]];
                mut.entityKind = "output";
                mut.entityId = routedOutputs[0];
                mut.volume = st.volume;
                mut.preMuteVolume = st.preMuteVolume;
                mut.muted = st.muted;
                sendTileMut = true;
            }
            else
            {
                sendFullSync = true;
            }
        }
        else if (!fallbackId.empty())
        {
            AudioMixer::StateReducer::ToggleOutputMute(m_audioState, fallbackId, stamp);
            auto const& st = m_audioState.outputDevices[fallbackId];
            mut.entityKind = "output";
            mut.entityId = fallbackId;
            mut.volume = st.volume;
            mut.preMuteVolume = st.preMuteVolume;
            mut.muted = st.muted;
            sendTileMut = true;
        }
        break;
    }
    }

    if (!skipRoutingSync)
    {
        SyncAudioMixerRoutingAndHardware();
    }
    if (sendFullSync)
    {
        SendAudioStateSyncToPeer();
    }
    else if (sendTileMut)
    {
        if (extraTileMut.has_value())
        {
            SendAudioTileMutationToPeer(*extraTileMut);
        }
        SendAudioTileMutationToPeer(mut);
    }
    bool hudPresented = false;
    if (hudControlKind.has_value() && !payload.suppressHud)
    {
        auto const resolved = AudioMixer::ResolveSliderHudTarget(
            *hudControlKind,
            hudControlEntityId,
            LocalAudioHostId(),
            m_audioState,
            OnlineAudioHostIds());
        if (resolved.useDirectUnroutedOutput)
        {
            hudPresented = PublishAudioMixerVolumeHudForTarget(
                std::string{},
                resolved.focusedOutputId,
                hudForceImmediate);
        }
        else
        {
            hudPresented = PublishAudioMixerVolumeHudForTarget(
                resolved.targetHostId,
                std::nullopt,
                hudForceImmediate,
                resolved.focusedOutputId);
        }
    }
    if (!hudPresented)
    {
        Notify();
    }
}

void AppState::SetShowAudioMixerInPanel(bool show)
{
    m_showAudioMixerInPanel = show;
    Config::SetShowAudioMixerInPanel(show);
    Notify();
}

void AppState::SetAutoSpeakerAec(bool enabled)
{
    m_autoSpeakerAecEnabled = enabled;
    Config::SetAutoSpeakerAecEnabled(enabled);
    SyncAudioMixerRoutingAndHardware();
    Notify();
}

void AppState::ToggleAllAudioHosts()
{
    auto const onlineHostIds = OnlineAudioHostIds();
    auto const stamp = NextAudioStamp();

    for (auto const& hid : onlineHostIds)
    {
        if (hid.empty()) continue;
        if (m_audioState.hostSources.find(hid) == m_audioState.hostSources.end())
        {
            m_audioState.hostSources[hid] = AudioMixer::VolumeMuteState{
                AudioMixer::kDefaultHostRestoreVolume,
                AudioMixer::kDefaultHostRestoreVolume,
                false,
                stamp
            };
        }
    }

    for (auto& [hid, st] : m_audioState.hostSources)
    {
        (void)hid;
        AudioMixer::NormalizeHostSourceState(st);
        st.stamp = stamp;
    }

    SyncAudioMixerRoutingAndHardware();
    SendAudioStateSyncToPeer();
    Notify();
}

void AppState::SetAudioExpandedColumn(int column)
{
    m_audioExpandedColumn = std::clamp(column, -1, 2);
    Config::SetAudioExpandedColumn(m_audioExpandedColumn);
    Notify();
}

void AppState::SetAudioRouterViewMode(int mode)
{
    int const normalized = Config::ClampAudioRouterViewMode(mode);
    m_audioViewMode = static_cast<TrayProtocol::AudioRouterViewMode>(normalized);
    Config::SetAudioRouterViewMode(normalized);
    Notify();
}

void AppState::SetAudioRouterExpanded(bool expanded)
{
    m_audioRouterExpanded = expanded;
    Config::SetAudioRouterExpanded(expanded);
    Notify();
}

void AppState::SetAudioMicExpanded(bool expanded)
{
    m_audioMicExpanded = expanded;
    Config::SetAudioMicExpanded(expanded);
    Notify();
}

void AppState::RescanVirtualMic()
{
    if (m_audioEngine)
    {
        m_audioEngine->TriggerCatalogRefresh();
    }
}

void AppState::ApplyPersistedAudioAcousticOffsets()
{
    if (!m_audioEngine) return;
    auto const offsets = Config::LoadAudioEndpointAcousticOffsets();
    for (auto const& [endpointId, offsetMs] : offsets)
    {
        if (!endpointId.empty() && std::isfinite(offsetMs))
        {
            (void)m_audioEngine->SetEndpointUserAcousticOffsetMs(endpointId, offsetMs);
        }
    }
}

bool AppState::SetAudioEndpointAcousticOffsetMs(std::string const& endpointGlobalId, double offsetMs)
{
    if (endpointGlobalId.empty() || !std::isfinite(offsetMs)) return false;
    double const clamped = std::clamp(offsetMs, -Config::kMaxAudioEndpointAcousticOffsetMs, Config::kMaxAudioEndpointAcousticOffsetMs);
    if (!Config::SetAudioEndpointAcousticOffsetMs(endpointGlobalId, clamped)) return false;
    if (m_audioEngine)
    {
        (void)m_audioEngine->SetEndpointUserAcousticOffsetMs(endpointGlobalId, clamped);
    }
    Notify();
    return true;
}

void AppState::ArmBluetoothMicTransitionGuardIfNeeded(std::string const& micGlobalId)
{
    if (micGlobalId.empty()) return;
    for (auto const& m : m_localAudioCatalog.mics)
    {
        if (m.globalId == micGlobalId
            && (m.kind == AudioMixer::AudioEndpointKind::HeadsetMic
                || AudioMixer::IsBluetoothAudioEndpointName(m.displayName)))
        {
            uint64_t const guardUntil = MonotonicNowMs() + 3000u;
            if (guardUntil > m_btHeadsetMicGuardUntilMs)
            {
                m_btHeadsetMicGuardUntilMs = guardUntil;
            }
            break;
        }
    }
}

bool AppState::IsBluetoothHeadsetOutputGuarded(std::string const& endpointGlobalId) const
{
    if (endpointGlobalId.empty()) return false;
    if (MonotonicNowMs() > m_btHeadsetMicGuardUntilMs) return false;
    for (auto const& o : m_localAudioCatalog.outputs)
    {
        if (o.globalId == endpointGlobalId)
        {
            return AudioMixer::IsPersonalHeadphoneOutput(o.kind)
                && AudioMixer::IsBluetoothAudioEndpointName(o.displayName);
        }
    }
    return false;
}

AppState::ActiveMicLiveState AppState::EvaluateActiveMicLiveState() const
{
    ActiveMicLiveState res{};
    if (!m_audioState.activeMicGlobalId.has_value() || m_audioState.activeMicGlobalId->empty())
    {
        return res;
    }

    std::string const& activeId = *m_audioState.activeMicGlobalId;
    for (auto const& m : m_localAudioCatalog.mics)
    {
        if (m.isOnline && m.globalId == activeId)
        {
            res.activeOnline = true;
            res.isLocal = true;
            break;
        }
    }
    if (!res.activeOnline && m_peerState.controlConnected && !m_peerState.peerHostId.empty())
    {
        if (auto catIt = m_remoteAudioCatalogs.find(m_peerState.peerHostId); catIt != m_remoteAudioCatalogs.end())
        {
            for (auto const& m : catIt->second.mics)
            {
                if (m.isOnline && m.globalId == activeId)
                {
                    res.activeOnline = true;
                    res.isLocal = false;
                    break;
                }
            }
        }
    }
    if (!res.activeOnline)
    {
        return res;
    }

    if (auto it = m_audioState.micStates.find(activeId); it != m_audioState.micStates.end())
    {
        res.muted = it->second.muted || (it->second.volume <= 0);
    }

    std::string const localHostId = LocalAudioHostId();
    res.localReceives = AudioMixer::ResolveMicReceiveEnabled(m_audioState.micReceivers, localHostId);
    bool const hasVirtualMic = (m_audioEngine && m_audioEngine->HasVirtualMicSink())
        || m_localAudioCatalog.hasVirtualMicSink;
    bool const localEffective = res.isLocal ? res.localReceives : (res.localReceives && hasVirtualMic);

    bool peerReceives = false;
    bool anyRemoteSubWantsMic = false;
    if (m_peerState.controlConnected && !m_peerState.peerHostId.empty())
    {
        peerReceives = AudioMixer::ResolveMicReceiveEnabled(m_audioState.micReceivers, m_peerState.peerHostId);
        for (auto const& [pid, sub] : m_remoteAudioSubscriptions)
        {
            (void)pid;
            if (sub.wantActiveMic)
            {
                anyRemoteSubWantsMic = true;
                break;
            }
        }
    }
    res.hasEffectiveRoute = localEffective || peerReceives || (res.isLocal && anyRemoteSubWantsMic);
    return res;
}

uint16_t AppState::GetLiveAudioMicLevelPermille() const
{
    auto const live = EvaluateActiveMicLiveState();
    if (!live.activeOnline || !live.hasEffectiveRoute || live.muted)
    {
        return 0u;
    }
    if (live.isLocal)
    {
        return m_audioEngine ? std::clamp<uint16_t>(m_audioEngine->GetActiveMicLevelPermille(), 0u, 1000u) : uint16_t{ 0u };
    }
    bool const hasVirtualMic = (m_audioEngine && m_audioEngine->HasVirtualMicSink())
        || m_localAudioCatalog.hasVirtualMicSink;
    if (live.localReceives && hasVirtualMic)
    {
        return m_audioEngine ? std::clamp<uint16_t>(m_audioEngine->GetActiveMicLevelPermille(), 0u, 1000u) : uint16_t{ 0u };
    }
    return std::clamp<uint16_t>(m_remoteActiveMicLevelPermille.load(std::memory_order_relaxed), 0u, 1000u);
}

bool AppState::ShouldPollLiveAudioMicLevel() const
{
    auto const live = EvaluateActiveMicLiveState();
    return live.activeOnline && live.hasEffectiveRoute && !live.muted;
}

bool AppState::ShouldSendAudioMicLevelToPeer() const
{
    if (!m_peerLink || !m_peerState.controlConnected)
    {
        return false;
    }
    if (m_lastSentMicLevelPermille != 0u)
    {
        return true;
    }
    auto const live = EvaluateActiveMicLiveState();
    return live.activeOnline && live.isLocal && live.hasEffectiveRoute && !live.muted;
}

void AppState::TickAudioMicLevelSync()
{
    if (!m_peerLink || !m_peerState.controlConnected)
    {
        m_lastSentMicLevelPermille = 0u;
        m_lastSentMicLevelMs = 0u;
        return;
    }

    auto const live = EvaluateActiveMicLiveState();
    bool const localCapturingUnmuted = live.activeOnline && live.isLocal && live.hasEffectiveRoute
        && !live.muted && m_audioEngine && m_audioEngine->IsRunning();
    uint64_t const nowMs = MonotonicNowMs();

    if (!localCapturingUnmuted)
    {
        if (m_lastSentMicLevelPermille != 0u)
        {
            AudioMixer::AudioDiagnosticStatsPacket pkt = m_audioEngine
                ? m_audioEngine->GetDiagnostics()
                : AudioMixer::AudioDiagnosticStatsPacket{};
            if (pkt.hostId.empty()) pkt.hostId = LocalAudioHostId();
            pkt.activeMicLevelPermille = uint16_t{ 0u };
            m_peerLink->SendControlJson(
                PeerProtocol::PeerMessageType::AudioDiagnosticStats,
                AudioMixer::SerializeAudioDiagnosticStats(pkt));
            m_lastSentMicLevelPermille = 0u;
            m_lastSentMicLevelMs = nowMs;
        }
        return;
    }

    uint16_t const cur = std::clamp<uint16_t>(m_audioEngine->GetActiveMicLevelPermille(), 0u, 1000u);
    uint16_t const delta = (cur >= m_lastSentMicLevelPermille)
        ? static_cast<uint16_t>(cur - m_lastSentMicLevelPermille)
        : static_cast<uint16_t>(m_lastSentMicLevelPermille - cur);
    bool const deltaReached = (delta >= 15u) || (cur == 0u && m_lastSentMicLevelPermille != 0u);
    bool const intervalElapsed = (m_lastSentMicLevelMs == 0u) || (nowMs >= m_lastSentMicLevelMs + 65u);
    if (deltaReached && intervalElapsed)
    {
        AudioMixer::AudioDiagnosticStatsPacket pkt = m_audioEngine->GetDiagnostics();
        if (pkt.hostId.empty()) pkt.hostId = LocalAudioHostId();
        pkt.activeMicLevelPermille = cur;
        m_peerLink->SendControlJson(
            PeerProtocol::PeerMessageType::AudioDiagnosticStats,
            AudioMixer::SerializeAudioDiagnosticStats(pkt));
        m_lastSentMicLevelPermille = cur;
        m_lastSentMicLevelMs = nowMs;
    }
}

void AppState::SendLocalAudioHelloOnlyToPeer(bool requestReply, char const* reason)
{
    if (!m_peerLink || !m_peerState.controlConnected) return;
    if (!m_audioEngine || !m_audioEngine->IsRunning()) return;

    AudioMixer::AudioSessionHelloPacket hello{};
    hello.v = 1;
    hello.hostId = LocalAudioHostId();
    hello.hostShortId = AudioMixer::DeriveHostShortId(hello.hostId);
    hello.udpMediaPort = m_audioEngine->GetBoundUdpPort();
    hello.sessionKeyHex = m_localAudioSessionKeyHex;
    hello.capabilities = { "pcm16_5ms", "dtx", "aec3" };
    if (m_audioEngine->GetAudioEngineBackend() == AudioMixer::AudioEngineBackend::RustSyncV3)
    {
        std::array<uint8_t, 32> key{};
        if (md_media_public_key(key.data()) == 0)
        {
            hello.capabilities.emplace_back("mda2-aead-v1:" + BytesToLowerHex(key.data(), key.size()));
            hello.capabilities.emplace_back("m2-udp-v1");
        }
    }
    hello.osVersion = "Windows";
    hello.requestReply = requestReply;
    m_peerLink->SendControlJson(
        PeerProtocol::PeerMessageType::AudioSessionHello,
        AudioMixer::SerializeAudioSessionHello(hello));
    {
        std::ostringstream oss;
        oss << "[Audio] ctrl tx 0x40 hello hostId=" << hello.hostId
            << " shortId=0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0') << hello.hostShortId
            << std::dec << " udpPort=" << hello.udpMediaPort
            << " reqReply=" << (hello.requestReply ? 1 : 0)
            << " reason=" << (reason ? reason : "handshake");
        MiDisplay::AppLogger::Shared().Info(oss.str(), MiDisplay::LogCategory::App);
    }
}

void AppState::MaybeSelfHealMissingPeerAudioSession(std::string const& reason)
{
    if (!m_peerLink || !m_peerState.controlConnected) return;
    if (!m_audioEngine || !m_audioEngine->IsRunning()) return;
    if (!m_peerState.peerHostId.empty() && m_audioEngine->HasPeerSession(m_peerState.peerHostId))
    {
        return;
    }
    uint64_t const nowMs = MonotonicNowMs();
    if (!AudioMixer::ShouldSendSelfHealAudioHello(nowMs, m_lastAudioHelloSelfHealMs))
    {
        return;
    }
    m_lastAudioHelloSelfHealMs = nowMs;
    std::string const fullReason = "self_heal:" + reason;
    SendLocalAudioHelloOnlyToPeer(/*requestReply=*/true, fullReason.c_str());
}

void AppState::SendAudioSessionHandshakeToPeer()
{
    if (!m_peerLink || !m_peerState.controlConnected) return;
    if (!m_audioEngine || !m_audioEngine->IsRunning())
    {
        StartAudioMixer();
        return;
    }

    SendLocalAudioHelloOnlyToPeer(/*requestReply=*/false, "peer_connected");

    // 发完 0x40 时重置 0x41/0x45 去重缓存，确保新会话必发一次
    m_hasSentAudioSubscription = false;
    m_lastSentWantSystemAudio = false;
    m_lastSentWantActiveMic = false;
    m_lastSentMaxActiveHwLatencyUs = 0u;
    m_lastSentAudioCatalogSig.clear();

    SendAudioCatalogSyncToPeer(/*force=*/true);
    SendAudioStateSyncToPeer();
    SendAudioStreamSubscriptionToPeer();
}

void AppState::SendAudioCatalogSyncToPeer(bool force)
{
    if (!m_peerLink || !m_peerState.controlConnected) return;
    AudioMixer::AudioCatalogSyncPacket cat = m_localAudioCatalog;
    cat.hostId = LocalAudioHostId();
    // 将投影后的显示器扬声器一并同步给对端
    std::vector<AudioMixer::OnlineDisplaySpeakerTarget> syncTargets;
    auto const combined = BuildCombinedAudioCatalog(&syncTargets);
    auto const resolvedTopo = BuildResolvedPhysicalTopology();
    auto const topoProj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(combined, resolvedTopo);
    LogAudioTopologyBindingDiagnostics(combined, syncTargets, resolvedTopo, topoProj);
    cat.outputs.clear();
    for (auto const& d : combined)
    {
        if (!d.isInput && d.hostId == cat.hostId)
        {
            cat.outputs.push_back(d);
        }
    }
    std::string sig;
    sig.reserve(512u);
    sig.append(cat.hasVirtualMicSink ? "1|" : "0|");
    sig.append(cat.virtualMicName);
    sig.push_back(';');
    for (auto const& m : cat.mics)
    {
        sig.append(m.globalId);
        sig.push_back(':');
        sig.append(m.displayName);
        sig.push_back(':');
        sig.push_back(m.isOnline ? '1' : '0');
        sig.push_back(',');
    }
    sig.push_back(';');
    for (auto const& o : cat.outputs)
    {
        sig.append(o.globalId);
        sig.push_back(':');
        sig.append(o.displayName);
        sig.push_back(':');
        sig.append(std::to_string(static_cast<int>(o.gainMode)));
        sig.push_back(':');
        sig.append(o.linkedDisplayKey.value_or(""));
        sig.push_back(':');
        sig.append(o.physicalDisplayKey.value_or(""));
        sig.push_back(':');
        sig.push_back(o.isOnline ? '1' : '0');
        sig.push_back(',');
    }
    if (!force && sig == m_lastSentAudioCatalogSig)
    {
        return;
    }
    m_lastSentAudioCatalogSig = std::move(sig);
    m_peerLink->SendControlJson(
        PeerProtocol::PeerMessageType::AudioCatalogSync,
        AudioMixer::SerializeAudioCatalogSync(cat));
}

void AppState::SendAudioStateSyncToPeer()
{
    if (!m_peerLink || !m_peerState.controlConnected) return;
    AudioMixer::AudioMixerStateSyncPacket pkt{};
    pkt.stateEpoch = ++m_audioStateEpoch;
    pkt.writerHostId = LocalAudioHostId();
    pkt.activeMicId = m_audioState.activeMicGlobalId;
    pkt.activeMicSelectionStamp = m_audioState.activeMicSelectionStamp;
    if (pkt.activeMicId.has_value())
    {
        if (auto it = m_audioState.micStates.find(*pkt.activeMicId); it != m_audioState.micStates.end())
        {
            pkt.micMuted = it->second.muted;
            pkt.micVolume = it->second.volume;
        }
    }
    pkt.micStates = m_audioState.micStates;
    for (auto const& [hid, enabled] : m_audioState.micReceivers)
    {
        if (enabled) pkt.micReceiverHostIds.push_back(hid);
    }
    pkt.micReceivers = m_audioState.micReceivers;
    pkt.micReceiverStamps = m_audioState.micReceiverStamps;
    pkt.hostStates = m_audioState.hostSources;
    pkt.outputStates = m_audioState.outputDevices;
    pkt.outputRoutes = m_audioState.outputRoutes;
    pkt.outputRouteStamps = m_audioState.outputRouteStamps;
    pkt.hasExplicitOutputRoutes = true;

    m_peerLink->SendControlJson(
        PeerProtocol::PeerMessageType::AudioMixerStateSync,
        AudioMixer::SerializeAudioMixerStateSync(pkt));
}

void AppState::SendAudioTileMutationToPeer(AudioMixer::AudioTileMutationPacket const& mut)
{
    if (!m_peerLink || !m_peerState.controlConnected) return;
    m_peerLink->SendControlJson(
        PeerProtocol::PeerMessageType::AudioTileMutation,
        AudioMixer::SerializeAudioTileMutation(mut));
}

void AppState::SendAudioStreamSubscriptionToPeer()
{
    if (!m_peerLink || !m_peerState.controlConnected || m_peerState.peerHostId.empty()) return;

    std::string const localHostId = LocalAudioHostId();
    std::string const& peerHostId = m_peerState.peerHostId;
    auto const onlineHostIds = OnlineAudioHostIds();
    auto const catalog = BuildCombinedAudioCatalog();

    // 1. 精确门控 0x45 wantSystemAudio（统一委托 AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio）：
    //    同时感知 m_audioState.micReceivers[peerHostId] 与 m_remoteAudioSubscriptions，解除跨机 0x45 订阅死锁；
    //    严禁在无跨机输出路由且对端未订阅本机麦的空载状态下，仅因本机装有 VB-Cable 虚拟麦就发 wantSys=1 把对端拉出 bypass。
    bool anyPeerWantsMic = AudioMixer::ResolveMicReceiveEnabled(m_audioState.micReceivers, peerHostId);
    if (!anyPeerWantsMic)
    {
        for (auto const& [pid, sub] : m_remoteAudioSubscriptions)
        {
            (void)pid;
            if (sub.wantActiveMic)
            {
                anyPeerWantsMic = true;
                break;
            }
        }
    }
    bool const localHasVirtualMic = (m_audioEngine && m_audioEngine->HasVirtualMicSink())
        || m_localAudioCatalog.hasVirtualMicSink;
    auto const subDecision = AudioMixer::StateReducer::EvaluateRemoteSystemAudioSubscription(
        m_audioState,
        catalog,
        onlineHostIds,
        localHostId,
        peerHostId,
        anyPeerWantsMic,
        localHasVirtualMic,
        m_autoSpeakerAecEnabled);
    bool const wantSysAudio = subDecision.wantSystemAudio;
    bool const forAecOnly = subDecision.forAecOnly;

    // 2. 是否需要拉取对端激活麦克风：当前唯一主麦归属对端、在线、未闭麦、本机勾选接收收音，且本机已安装虚拟麦桥接（修复 H9）
    bool activeMicMuted = false;
    if (m_audioState.activeMicGlobalId.has_value() && !m_audioState.activeMicGlobalId->empty())
    {
        if (auto it = m_audioState.micStates.find(*m_audioState.activeMicGlobalId); it != m_audioState.micStates.end())
        {
            activeMicMuted = it->second.muted || it->second.volume <= 0;
        }
    }
    bool const localReceivesMic = AudioMixer::ResolveMicReceiveEnabled(m_audioState.micReceivers, localHostId);
    bool wantActiveMic = false;
    if (m_audioState.activeMicGlobalId.has_value())
    {
        bool micOnPeer = false;
        for (auto const& d : catalog)
        {
            if (d.isInput && d.isOnline && d.globalId == *m_audioState.activeMicGlobalId && d.hostId == peerHostId)
            {
                micOnPeer = true;
                break;
            }
        }
        wantActiveMic = micOnPeer && !activeMicMuted && localReceivesMic && localHasVirtualMic;
    }

    uint32_t const localMaxHwUs = m_audioEngine ? m_audioEngine->GetMaxActiveOutputHwLatencyUs() : 0u;
    uint32_t const effectiveMaxHwUs = forAecOnly ? 0u : localMaxHwUs;
    uint32_t const sentHwDedupKey = forAecOnly ? 0x80000000u : (effectiveMaxHwUs & 0x7FFFFFFFu);
    if (m_hasSentAudioSubscription
        && wantSysAudio == m_lastSentWantSystemAudio
        && wantActiveMic == m_lastSentWantActiveMic
        && sentHwDedupKey == m_lastSentMaxActiveHwLatencyUs)
    {
        return;
    }
    bool const nowSubscribed = (wantSysAudio || wantActiveMic);
    bool const streamNewlyActivated = (!m_hasSentAudioSubscription && nowSubscribed)
        || (!m_lastSentWantSystemAudio && wantSysAudio)
        || (!m_lastSentWantActiveMic && wantActiveMic);
    m_hasSentAudioSubscription = true;
    m_lastSentWantSystemAudio = wantSysAudio;
    m_lastSentWantActiveMic = wantActiveMic;
    m_lastSentMaxActiveHwLatencyUs = sentHwDedupKey;

    AudioMixer::AudioStreamSubscriptionPacket sub{};
    sub.subscriberHostId = localHostId;
    sub.wantSystemAudio = wantSysAudio;
    sub.wantActiveMic = wantActiveMic;
    sub.targetUdpPort = m_audioEngine ? m_audioEngine->GetBoundUdpPort() : PeerProtocol::kUdpAudioMediaPort;
    sub.maxActiveHwLatencyUs = effectiveMaxHwUs;
    sub.forAecOnly = forAecOnly;
    m_peerLink->SendControlJson(
        PeerProtocol::PeerMessageType::AudioStreamSubscription,
        AudioMixer::SerializeAudioStreamSubscription(sub));
    if (m_audioEngine)
    {
        if (streamNewlyActivated)
        {
            m_audioEngine->TriggerMediaProbeOnSubscription(peerHostId);
        }
        else if (!nowSubscribed)
        {
            m_audioEngine->ClearMediaProbeSubscriptionExpectation(peerHostId);
        }
    }
    {
        std::ostringstream oss;
        oss << "[Audio] ctrl tx 0x45 sub peer=" << m_peerState.peerHostId
            << " wantSys=" << (sub.wantSystemAudio ? 1 : 0)
            << " forAecOnly=" << (sub.forAecOnly ? 1 : 0)
            << " wantMic=" << (sub.wantActiveMic ? 1 : 0)
            << " udpPort=" << sub.targetUdpPort
            << " maxHwUs=" << sub.maxActiveHwLatencyUs;
        MiDisplay::AppLogger::Shared().Info(oss.str(), MiDisplay::LogCategory::App);
    }
}

void AppState::HandlePeerAudioControlMessage(PeerProtocol::PeerMessageType msgType, std::string_view json)
{
    switch (msgType)
    {
    case PeerProtocol::PeerMessageType::AudioSessionHello:
        if (auto pkt = AudioMixer::ParseAudioSessionHello(json))
        {
            uint32_t const resolvedShortId = pkt->hostShortId != 0u
                ? pkt->hostShortId
                : AudioMixer::DeriveHostShortId(pkt->hostId);
            {
                std::ostringstream oss;
                oss << "[Audio] ctrl rx 0x40 hello hostId=" << pkt->hostId
                    << " shortId=0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0') << resolvedShortId
                    << std::dec << " udpPort=" << pkt->udpMediaPort
                    << " reqReply=" << (pkt->requestReply ? 1 : 0);
                MiDisplay::AppLogger::Shared().Info(oss.str(), MiDisplay::LogCategory::App);
            }
            std::array<uint8_t, AudioMixer::kSessionKeyBytes> key16{};
            if (!m_audioEngine || !m_audioEngine->IsRunning())
            {
                m_pendingPeerAudioHello = *pkt;
                std::ostringstream oss;
                oss << "[Audio] ctrl rx 0x40 cached_until_engine_ready hostId=" << pkt->hostId;
                MiDisplay::AppLogger::Shared().Info(oss.str(), MiDisplay::LogCategory::App);
            }
            else if (HexToBytes16(pkt->sessionKeyHex, key16))
            {
                std::optional<AudioMixer::PeerAudioHelloFingerprint> prevFp;
                if (auto fpIt = m_peerAudioHelloFingerprints.find(pkt->hostId); fpIt != m_peerAudioHelloFingerprints.end())
                {
                    prevFp = fpIt->second;
                }
                AudioMixer::PeerAudioHelloFingerprint const incomingFp{
                    pkt->sessionKeyHex,
                    pkt->udpMediaPort,
                    resolvedShortId
                };
                bool const shouldReplyHello = AudioMixer::ShouldReplyToAudioSessionHello(
                    prevFp,
                    incomingFp,
                    pkt->requestReply);
                m_peerAudioHelloFingerprints[pkt->hostId] = incomingFp;

                std::string const peerPubHex = AudioMixer::MediaPeerPublicHex(pkt->capabilities);
                m_peerAudioSecureMediaActive = !peerPubHex.empty();
                m_peerAudioOpusCapable =
                    std::find(pkt->capabilities.begin(), pkt->capabilities.end(), "opus-48k") != pkt->capabilities.end()
                    || std::find(pkt->capabilities.begin(), pkt->capabilities.end(), "opus") != pkt->capabilities.end();
                PeerLink::StateSnapshot const liveSnap = m_peerLink ? m_peerLink->GetStateSnapshot() : m_peerState;
                m_audioEngine->ConfigurePeerSession(
                    pkt->hostId,
                    resolvedShortId,
                    FormatPeerUdpTarget(liveSnap),
                    pkt->udpMediaPort,
                    key16,
                    peerPubHex,
                    std::find(pkt->capabilities.begin(), pkt->capabilities.end(), "m2-udp-v1") != pkt->capabilities.end());
                m_audioEngine->UpdateMediaClock(pkt->hostId, AudioMixer::MediaClockOffset(
                    LocalAudioHostId(), pkt->hostId, liveSnap.peerOs,
                    liveSnap.clockSynchronized, liveSnap.clockPeerMinusLocalOffsetUs));
                if (shouldReplyHello)
                {
                    SendLocalAudioHelloOnlyToPeer(
                        /*requestReply=*/false,
                        pkt->requestReply ? "reply_requested" : "peer_hello_changed");
                }
                SyncAudioMixerRoutingAndHardware();
            }
            else
            {
                std::ostringstream oss;
                oss << "[Audio] ctrl key warn msg=0x40 hostId=" << pkt->hostId << " reason=invalid_session_key";
                MiDisplay::AppLogger::Shared().Warn(oss.str(), MiDisplay::LogCategory::App);
            }
        }
        else
        {
            std::ostringstream oss;
            oss << "[Audio] ctrl decode warn msg=0x40 len=" << json.size();
            MiDisplay::AppLogger::Shared().Warn(oss.str(), MiDisplay::LogCategory::App);
        }
        break;

    case PeerProtocol::PeerMessageType::AudioCatalogSync:
        if (auto pkt = AudioMixer::ParseAudioCatalogSync(json))
        {
            auto prevIt = m_remoteAudioCatalogs.find(pkt->hostId);
            bool const countChanged = (prevIt == m_remoteAudioCatalogs.end())
                || (prevIt->second.mics.size() != pkt->mics.size())
                || (prevIt->second.outputs.size() != pkt->outputs.size())
                || (prevIt->second.hasVirtualMicSink != pkt->hasVirtualMicSink);
            if (countChanged)
            {
                std::ostringstream oss;
                oss << "[Audio] ctrl rx 0x41 catalog hostId=" << pkt->hostId
                    << " rev=" << pkt->catalogRev
                    << " mics=" << pkt->mics.size()
                    << " outputs=" << pkt->outputs.size()
                    << " hasVmic=" << (pkt->hasVirtualMicSink ? 1 : 0);
                MiDisplay::AppLogger::Shared().Info(oss.str(), MiDisplay::LogCategory::App);
            }
            m_remoteAudioCatalogs[pkt->hostId] = std::move(*pkt);
            EnsureAudioMixerDefaults();
            ReconcilePhysicalTopologyAudio();
            SyncAudioMixerRoutingAndHardware();
            Notify();
        }
        else
        {
            std::ostringstream oss;
            oss << "[Audio] ctrl decode warn msg=0x41 len=" << json.size();
            MiDisplay::AppLogger::Shared().Warn(oss.str(), MiDisplay::LogCategory::App);
        }
        break;

    case PeerProtocol::PeerMessageType::AudioMixerStateSync:
        if (auto pkt = AudioMixer::ParseAudioMixerStateSync(json))
        {
            if (pkt->stateEpoch > m_audioStateEpoch) m_audioStateEpoch = pkt->stateEpoch;
            uint64_t const maxLamport = AudioMixer::MaxEntityLamportSeq(*pkt);
            m_audioLamportClock = std::max({
                m_audioLamportClock,
                pkt->stateEpoch,
                maxLamport
            });
            {
                std::ostringstream oss;
                oss << "[Audio] ctrl rx 0x42 sync from=" << pkt->writerHostId
                    << " epoch=" << pkt->stateEpoch
                    << " maxLamport=" << maxLamport
                    << " clock=" << m_audioLamportClock
                    << " explicitRoutes=" << (pkt->hasExplicitOutputRoutes ? 1 : 0);
                MiDisplay::AppLogger::Shared().Info(oss.str(), MiDisplay::LogCategory::App);
            }
            AudioMixer::StateReducer::MergeFullState(m_audioState, *pkt);
            SyncAudioMixerRoutingAndHardware();
            Notify();
        }
        else
        {
            std::ostringstream oss;
            oss << "[Audio] ctrl decode warn msg=0x42 len=" << json.size();
            MiDisplay::AppLogger::Shared().Warn(oss.str(), MiDisplay::LogCategory::App);
        }
        break;

    case PeerProtocol::PeerMessageType::AudioTileMutation:
        if (auto pkt = AudioMixer::ParseAudioTileMutation(json))
        {
            if (pkt->lamportSeq > m_audioLamportClock) m_audioLamportClock = pkt->lamportSeq;
            if (AudioMixer::StateReducer::ApplyTileMutation(m_audioState, *pkt))
            {
                bool const isInactiveMicPreset = (pkt->entityKind == "mic")
                    && (!m_audioState.activeMicGlobalId.has_value()
                        || *m_audioState.activeMicGlobalId != pkt->entityId);
                if (!isInactiveMicPreset)
                {
                    if (pkt->entityKind == "mic" && pkt->muted)
                    {
                        m_remoteActiveMicLevelPermille.store(0u, std::memory_order_relaxed);
                    }
                    SyncAudioMixerRoutingAndHardware();
                }
                Notify();
            }
        }
        else
        {
            std::ostringstream oss;
            oss << "[Audio] ctrl decode warn msg=0x43 len=" << json.size();
            MiDisplay::AppLogger::Shared().Warn(oss.str(), MiDisplay::LogCategory::App);
        }
        break;

    case PeerProtocol::PeerMessageType::AudioGlobalVolumeStep:
        if (auto pkt = AudioMixer::ParseAudioGlobalVolumeStep(json))
        {
            std::string const localHostId = LocalAudioHostId();
            if (!AudioMixer::ShouldAcceptGlobalVolumeStep(*pkt, localHostId, m_audioStepDedupWindow))
            {
                break;
            }
            auto const catalog = BuildCombinedAudioCatalog();
            auto const onlineHostIds = OnlineAudioHostIds();
            auto const resolvedTopo = BuildResolvedPhysicalTopology();
            auto const topoProj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(catalog, resolvedTopo);
            AudioMixer::StateReducer::ApplyGlobalVolumeStep(
                m_audioState,
                catalog,
                onlineHostIds,
                pkt->action,
                pkt->deltaPct,
                NextAudioStamp(),
                pkt->targetHostId,
                &topoProj);
            SyncAudioMixerRoutingAndHardware();
            if (AudioMixer::ShouldPresentVolumeHudOnReceiver(pkt->targetHostId, localHostId))
            {
                if (!PublishAudioMixerVolumeHudForTarget(pkt->targetHostId, std::nullopt, /*forceImmediate=*/true))
                {
                    Notify();
                }
            }
            else
            {
                Notify();
            }
        }
        else
        {
            std::ostringstream oss;
            oss << "[Audio] ctrl decode warn msg=0x44 len=" << json.size();
            MiDisplay::AppLogger::Shared().Warn(oss.str(), MiDisplay::LogCategory::App);
        }
        break;

    case PeerProtocol::PeerMessageType::AudioStreamSubscription:
        if (auto pkt = AudioMixer::ParseAudioStreamSubscription(json))
        {
            auto prevIt = m_remoteAudioSubscriptions.find(pkt->subscriberHostId);
            bool const subChanged = (prevIt == m_remoteAudioSubscriptions.end())
                || (prevIt->second.wantSystemAudio != pkt->wantSystemAudio)
                || (prevIt->second.wantActiveMic != pkt->wantActiveMic)
                || (prevIt->second.maxActiveHwLatencyUs != pkt->maxActiveHwLatencyUs);
            if (subChanged)
            {
                std::ostringstream oss;
                oss << "[Audio] ctrl rx 0x45 sub peer=" << pkt->subscriberHostId
                    << " wantSys=" << (pkt->wantSystemAudio ? 1 : 0)
                    << " wantMic=" << (pkt->wantActiveMic ? 1 : 0)
                    << " udpPort=" << pkt->targetUdpPort
                    << " maxHwUs=" << pkt->maxActiveHwLatencyUs;
                MiDisplay::AppLogger::Shared().Info(oss.str(), MiDisplay::LogCategory::App);
            }
            m_remoteAudioSubscriptions[pkt->subscriberHostId] = *pkt;
            if (m_audioEngine && !m_audioEngine->HasPeerSession(pkt->subscriberHostId))
            {
                MaybeSelfHealMissingPeerAudioSession("rx_0x45_missing_session");
            }
            SyncAudioMixerRoutingAndHardware();
        }
        else
        {
            std::ostringstream oss;
            oss << "[Audio] ctrl decode warn msg=0x45 len=" << json.size();
            MiDisplay::AppLogger::Shared().Warn(oss.str(), MiDisplay::LogCategory::App);
        }
        break;

    case PeerProtocol::PeerMessageType::AudioDiagnosticStats:
        if (auto pkt = AudioMixer::ParseAudioDiagnosticStats(json))
        {
            if (pkt->hostId != LocalAudioHostId() && pkt->activeMicLevelPermille.has_value())
            {
                uint16_t const clamped = std::clamp<uint16_t>(*pkt->activeMicLevelPermille, 0u, 1000u);
                m_remoteActiveMicLevelPermille.store(clamped, std::memory_order_relaxed);
            }
        }
        break;

    default:
        break;
    }
}

void AppState::HandleAudioOutputDisconnected(std::string const& endpointGlobalId, bool /*isPersonalHeadphone*/)
{
    if (IsBluetoothHeadsetOutputGuarded(endpointGlobalId))
    {
        MiDisplay::AppLogger::Shared().Info(
            "[Audio] suppressed transient Bluetooth headset disconnect during 3s HFP/A2DP guard endpoint="
                + endpointGlobalId,
            MiDisplay::LogCategory::App);
        return;
    }

    auto const res = AudioMixer::StateReducer::HandleOutputDisconnected(
        m_audioState,
        m_localAudioCatalog.outputs,
        endpointGlobalId,
        NextAudioStamp(),
        OnlineAudioHostIds());

    if (res.shouldEngageLocalMuteGuard && m_audioEngine)
    {
        std::ostringstream oss;
        oss << "[Audio] output disconnected endpoint=" << endpointGlobalId
            << " headphone=" << (res.wasPersonalHeadphone ? 1 : 0)
            << " antiEmbarrassmentGuard=1 remainingActive=" << res.remainingActiveOutputsOnHost;
        MiDisplay::AppLogger::Shared().Warn(oss.str(), MiDisplay::LogCategory::App);
        m_audioEngine->EngageAntiEmbarrassmentMuteGuard();
        PublishAudioMixerVolumeHud(L"耳机已断开 · 已自动静音防外放");
    }
    else
    {
        std::ostringstream oss;
        oss << "[Audio] output disconnected endpoint=" << endpointGlobalId
            << " headphone=" << (res.wasPersonalHeadphone ? 1 : 0)
            << " antiEmbarrassmentGuard=0 remainingActive=" << res.remainingActiveOutputsOnHost;
        MiDisplay::AppLogger::Shared().Info(oss.str(), MiDisplay::LogCategory::App);
    }

    SyncAudioMixerRoutingAndHardware();
    SendAudioStateSyncToPeer();
    Notify();
}

void AppState::HandleAudioOutputDegradedFallback(std::string const& endpointGlobalId)
{
    if (endpointGlobalId.empty()) return;
    if (IsBluetoothHeadsetOutputGuarded(endpointGlobalId))
    {
        MiDisplay::AppLogger::Shared().Info(
            "[Audio] suppressed transient Bluetooth headset degraded fallback during 3s HFP/A2DP guard endpoint="
                + endpointGlobalId,
            MiDisplay::LogCategory::App);
        return;
    }
    {
        std::ostringstream oss;
        oss << "[Audio] output degraded fallback muted endpoint=" << endpointGlobalId
            << " reason=backoff_exhausted_5x";
        MiDisplay::AppLogger::Shared().Warn(oss.str(), MiDisplay::LogCategory::App);
    }
    auto const stamp = NextAudioStamp();
    auto& st = m_audioState.outputDevices[endpointGlobalId];
    if (st.volume > 0)
    {
        st.preMuteVolume = st.volume;
    }
    st.muted = true;
    st.stamp = stamp;

    AudioMixer::AudioTileMutationPacket mut{};
    mut.entityKind = "output";
    mut.entityId = endpointGlobalId;
    mut.volume = st.volume;
    mut.preMuteVolume = st.preMuteVolume;
    mut.muted = true;
    mut.lamportSeq = stamp.lamportSeq;
    mut.writerHostId = stamp.writerHostId;
    SendAudioTileMutationToPeer(mut);

    // 仅安全回退该故障端点为静音并重对账，绝不解静音默认扬声器
    SyncAudioMixerRoutingAndHardware();
    Notify();
}

void AppState::HandleAudioHardwareVolumeChanged(std::string const& endpointGlobalId, int volume0To100, bool muted)
{
    auto const stamp = NextAudioStamp();
    auto& st = m_audioState.outputDevices[endpointGlobalId];
    st.volume = std::clamp(volume0To100, 0, 100);
    if (st.volume > 0) st.preMuteVolume = st.volume;
    st.muted = muted;
    st.stamp = stamp;

    // 同步刷新脏硬件缓存，避免后续对账把刚收到的物理旋钮变化重复写回
    std::string const prefix = LocalAudioHostId() + "::";
    std::string const platformUid = (endpointGlobalId.size() > prefix.size()
        && endpointGlobalId.compare(0, prefix.size(), prefix) == 0)
        ? endpointGlobalId.substr(prefix.size())
        : endpointGlobalId;
    m_lastRequestedHwVolumeByUid[platformUid] = AudioMixer::CoalescedRoutingCoordinator::HwVolumeRequest{
        st.volume,
        st.muted
    };

    AudioMixer::AudioTileMutationPacket mut{};
    mut.entityKind = "output";
    mut.entityId = endpointGlobalId;
    mut.volume = st.volume;
    mut.preMuteVolume = st.preMuteVolume;
    mut.muted = st.muted;
    mut.lamportSeq = stamp.lamportSeq;
    mut.writerHostId = stamp.writerHostId;
    SendAudioTileMutationToPeer(mut);
    SyncAudioMixerRoutingAndHardware();
    Notify();
}

void AppState::HandleAudioMicHardwareVolumeChanged(std::string const& endpointGlobalId, int volume0To100, bool muted)
{
    auto const stamp = NextAudioStamp();
    auto& st = m_audioState.micStates[endpointGlobalId];
    st.volume = std::clamp(volume0To100, 0, 100);
    if (st.volume > 0) st.preMuteVolume = st.volume;
    st.muted = muted;
    st.stamp = stamp;

    std::string const prefix = LocalAudioHostId() + "::";
    std::string const platformUid = (endpointGlobalId.size() > prefix.size()
        && endpointGlobalId.compare(0, prefix.size(), prefix) == 0)
        ? endpointGlobalId.substr(prefix.size())
        : endpointGlobalId;
    m_lastRequestedHwVolumeByUid[platformUid] = AudioMixer::CoalescedRoutingCoordinator::HwVolumeRequest{
        st.volume,
        st.muted
    };

    AudioMixer::AudioTileMutationPacket mut{};
    mut.entityKind = "mic";
    mut.entityId = endpointGlobalId;
    mut.volume = st.volume;
    mut.preMuteVolume = st.preMuteVolume;
    mut.muted = st.muted;
    mut.lamportSeq = stamp.lamportSeq;
    mut.writerHostId = stamp.writerHostId;
    SendAudioTileMutationToPeer(mut);
    SyncAudioMixerRoutingAndHardware();
    Notify();
}

std::pair<std::string, bool> AppState::ResolveAudioHostHudIdentity(std::string const& hostId) const
{
    std::string const localHostId = LocalAudioHostId();
    if (hostId.empty() || hostId == localHostId)
    {
        return { Config::LocalComputerNameUtf8(), false };
    }
    if (hostId == m_peerState.peerHostId)
    {
        std::string name = m_peerState.peerHostName;
        std::string os = m_peerState.peerOs;
        if (name.empty() && m_peerConfig.trustedPeer.has_value()
            && m_peerConfig.trustedPeer->peerHostId == hostId)
        {
            name = m_peerConfig.trustedPeer->peerHostName;
        }
        if (os.empty() && m_peerConfig.trustedPeer.has_value()
            && m_peerConfig.trustedPeer->peerHostId == hostId)
        {
            os = m_peerConfig.trustedPeer->peerOs;
        }
        return { std::move(name), PhysicalTopology::Detail::IsMacOsTag(os) };
    }
    if (m_peerConfig.trustedPeer.has_value() && m_peerConfig.trustedPeer->peerHostId == hostId)
    {
        return {
            m_peerConfig.trustedPeer->peerHostName,
            PhysicalTopology::Detail::IsMacOsTag(m_peerConfig.trustedPeer->peerOs)
        };
    }
    if (auto it = m_remoteAudioCatalogs.find(hostId); it != m_remoteAudioCatalogs.end())
    {
        for (auto const& o : it->second.outputs)
        {
            if (!o.hostShortName.empty())
            {
                return { o.hostShortName, false };
            }
        }
    }
    return { {}, false };
}

void AppState::PresentAudioHudNow(
    std::string const& labelUtf8,
    int value0To100,
    bool muted,
    std::optional<SystemDisplay::DisplayInfo> const& targetDisplay)
{
    HudPayload hud{};
    hud.mode = TrayProtocol::HudMode::Volume;
    hud.max = 100;
    hud.headline = Util::Utf8ToWide(labelUtf8);
    hud.subtitle.clear();
    hud.value = std::clamp(value0To100, 0, 100);
    hud.muted = muted;
    FillHudTarget(hud, ActiveEntry(), targetDisplay);
    m_hud = std::move(hud);
    PublishHud();
}

void AppState::ScheduleAudioHudTrailingFlush(uint64_t delayMs)
{
    if (m_audioHudTrailingScheduled)
    {
        return;
    }
    m_audioHudTrailingScheduled = true;
    uint64_t const token = ++m_audioHudTrailingToken;
    uint64_t const waitMs = std::clamp<uint64_t>(delayMs, 1u, 100u);
    auto weakSelf = weak_from_this();
    auto dispatch = m_dispatch;
    try
    {
        std::thread([weakSelf, dispatch, token, waitMs] {
            std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
            if (dispatch)
            {
                dispatch([weakSelf, token] {
                    auto self = weakSelf.lock();
                    if (!self || self->m_audioHudTrailingToken != token) return;
                    self->m_audioHudTrailingScheduled = false;
                    auto flushed = self->m_audioHudThrottle.FlushTrailing(self->MonotonicNowMs());
                    if (!flushed.has_value())
                    {
                        self->m_pendingAudioHudDisplay.reset();
                        return;
                    }
                    auto targetDisplay = SystemDisplay::DisplayAtCursor();
                    if (!targetDisplay.has_value())
                    {
                        targetDisplay = self->m_pendingAudioHudDisplay.has_value()
                            ? self->m_pendingAudioHudDisplay
                            : self->CachedDisplayAtCursor();
                    }
                    self->m_pendingAudioHudDisplay.reset();
                    self->PresentAudioHudNow(
                        flushed->label,
                        flushed->value,
                        flushed->muted,
                        targetDisplay);
                });
            }
        }).detach();
    }
    catch (...)
    {
        m_audioHudTrailingScheduled = false;
    }
}

bool AppState::PublishAudioMixerVolumeHudForTarget(
    std::string const& targetHostId,
    std::optional<std::string> const& directUnroutedOutputId,
    bool forceImmediate,
    std::string const& preferredFocusedOutputId)
{
    auto const catalog = BuildCombinedAudioCatalog();
    auto const onlineHostIds = OnlineAudioHostIds();
    auto const resolvedTopo = BuildResolvedPhysicalTopology();
    auto const topoProj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(catalog, resolvedTopo);

    AudioMixer::VolumeHudPresentation pres{};
    if (directUnroutedOutputId.has_value() && !directUnroutedOutputId->empty())
    {
        AudioMixer::AudioEndpointDescriptor const* found = nullptr;
        for (auto const& d : catalog)
        {
            if (!d.isInput && d.globalId == *directUnroutedOutputId)
            {
                found = &d;
                break;
            }
        }
        if (found == nullptr)
        {
            return false;
        }
        auto const [rawHostName, hostIsMac] = ResolveAudioHostHudIdentity(found->hostId);
        pres = AudioMixer::FormatDirectUnroutedOutputHudPresentation(
            *found,
            hostIsMac,
            m_audioState,
            &topoProj,
            rawHostName);
    }
    else
    {
        std::string const effectiveHostId = targetHostId.empty() ? LocalAudioHostId() : targetHostId;
        auto const [rawHostName, hostIsMac] = ResolveAudioHostHudIdentity(effectiveHostId);
        std::string const effectiveFocus = !preferredFocusedOutputId.empty()
            ? preferredFocusedOutputId
            : m_audioFocusedOutputId;
        pres = AudioMixer::FormatVolumeHudPresentation(
            rawHostName,
            hostIsMac,
            effectiveHostId,
            m_audioState,
            catalog,
            onlineHostIds,
            effectiveFocus,
            &topoProj);
    }

    auto targetDisplay = SystemDisplay::DisplayAtCursor();
    if (!targetDisplay.has_value())
    {
        targetDisplay = CachedDisplayAtCursor();
    }
    std::string const displayKey = targetDisplay.has_value()
        ? Util::WideToUtf8(targetDisplay->stableKey)
        : std::string{};

    AudioMixer::AudioHudPresentKey key{};
    key.label = pres.label;
    key.value = pres.value;
    key.muted = pres.muted;
    key.displayKey = displayKey;

    auto const decision = m_audioHudThrottle.Evaluate(key, MonotonicNowMs(), forceImmediate);
    if (decision.action == AudioMixer::AudioHudPresentAction::Skip)
    {
        return false;
    }
    if (decision.action == AudioMixer::AudioHudPresentAction::DeferTrailing)
    {
        m_pendingAudioHudDisplay = targetDisplay;
        ScheduleAudioHudTrailingFlush(decision.deferDelayMs);
        return false;
    }

    ++m_audioHudTrailingToken;
    m_audioHudTrailingScheduled = false;
    m_pendingAudioHudDisplay.reset();
    PresentAudioHudNow(pres.label, pres.value, pres.muted, targetDisplay);
    return true;
}

void AppState::PublishAudioMixerVolumeHud(std::wstring const& overrideHeadline)
{
    if (!overrideHeadline.empty())
    {
        auto targetDisplay = SystemDisplay::DisplayAtCursor();
        if (!targetDisplay.has_value())
        {
            targetDisplay = CachedDisplayAtCursor();
        }
        ++m_audioHudTrailingToken;
        m_audioHudTrailingScheduled = false;
        m_pendingAudioHudDisplay.reset();
        m_audioHudThrottle.Reset();

        HudPayload hud{};
        hud.mode = TrayProtocol::HudMode::Volume;
        hud.max = 100;
        hud.headline = overrideHeadline;
        hud.subtitle.clear();
        hud.value = 0;
        hud.muted = true;
        FillHudTarget(hud, ActiveEntry(), targetDisplay);
        m_hud = std::move(hud);
        PublishHud();
        return;
    }

    (void)PublishAudioMixerVolumeHudForTarget(LocalAudioHostId(), std::nullopt, /*forceImmediate=*/true);
}
