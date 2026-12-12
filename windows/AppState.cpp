#include "pch.h"

#include "AppState.h"
#include "Adb.h"
#include "Config.h"
#include "Device.h"
#include "Util.h"

#include <algorithm>
#include <cmath>
#include <cwchar>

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
}

AppState::AppState(Dispatch dispatch) : m_dispatch(std::move(dispatch))
{
    ReloadProfiles();
}

AppState::~AppState()
{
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
    return entry && entry->selection.IsOnline();
}

bool AppState::AdbMissing() const
{
    auto const* entry = ActiveEntry();
    if (!entry) return false;
    return !entry->profile.HasValidBle() && entry->profile.HasValidAdb() && entry->adbMissing;
}

bool AppState::Configured() const
{
    auto const* entry = ActiveEntry();
    return entry && entry->profile.HasAnyTransport();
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
    return entry && entry->selection.IsOnline() && entry->lastKnownVolume >= 0;
}

std::wstring AppState::CurrentSourceName() const
{
    return SourceName(CurrentSource().value_or(-1));
}

std::wstring AppState::TrayTooltip() const
{
    auto const* entry = ActiveEntry();
    if (!entry || !entry->profile.HasAnyTransport())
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
        prefix += L" · " + entry->profile.DisplayName();
    }
    return prefix + L" · " + FormatStatusSummary(*entry);
}

std::wstring AppState::FormatStatusSummary(MonitorEntry const& entry)
{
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

    for (int i = 0; i < count; ++i)
    {
        CopyWideTruncated(
            snap.monitors[i].name,
            std::size(snap.monitors[i].name),
            m_monitors[static_cast<size_t>(i)]->profile.DisplayName());
        snap.monitors[i].online = m_monitors[static_cast<size_t>(i)]->selection.IsOnline();
    }

    if (auto const* entry = ActiveEntry())
    {
        snap.source = entry->currentSource.value_or(-1);
        snap.volume = static_cast<int>(std::lround(entry->volume));
        snap.maximum = std::max(1, static_cast<int>(std::lround(entry->volumeMax)));
        snap.backlight = static_cast<int>(std::lround(entry->backlight));
        snap.online = entry->selection.IsOnline();
        snap.adbMissing = AdbMissing();
        snap.configured = entry->profile.HasAnyTransport();
        snap.muted = entry->muted;
        snap.activeChannel = ToProtocolChannel(entry->selection.primary);
        snap.standbyChannel = ToProtocolChannel(entry->selection.standbyOnline);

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

        CopyWideTruncated(snap.selectedName, std::size(snap.selectedName), entry->profile.DisplayName());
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
    }
    else
    {
        CopyWideTruncated(snap.selectedName, std::size(snap.selectedName), L"Redmi G Pro 27U");
        CopyWideTruncated(snap.statusSummary, std::size(snap.statusSummary), L"未配置设备地址");
    }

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

    // 清理被删除的显示器会话
    for (auto const& removed : m_monitors)
    {
        StopEntry(removed);
    }

    m_monitors = std::move(updated);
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
}

void AppState::StartEntry(std::shared_ptr<MonitorEntry> const& entry)
{
    ++entry->connectionGeneration;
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
}

void AppState::StopEntry(std::shared_ptr<MonitorEntry> const& entry)
{
    ++entry->connectionGeneration;
    if (entry->adbVolumeQueue)
    {
        entry->adbVolumeQueue->Cancel();
        entry->adbVolumeQueue.reset();
    }
    entry->pendingBleVolume.reset();
    ++entry->bleDebounceToken;
    if (m_bleManager)
    {
        m_bleManager->RemoveTarget(entry->profile.id);
    }
}

void AppState::RecomputeRouting(MonitorEntry& entry, std::optional<BleProtocol::TransportKind> failedPrimary)
{
    entry.bleHealth.configured = entry.profile.HasValidBle();
    entry.adbHealth.configured = entry.profile.HasValidAdb();
    entry.selection = BleProtocol::TransportRouter::Select(entry.bleHealth, entry.adbHealth, failedPrimary);
}

void AppState::MarkPrimaryFailed(MonitorEntry& entry, BleProtocol::TransportKind kind)
{
    if (kind == BleProtocol::TransportKind::Bluetooth)
    {
        entry.bleHealth.online = false;
        entry.bleHealth.latencyMs.reset();
    }
    else
    {
        entry.adbHealth.online = false;
        entry.adbHealth.latencyMs.reset();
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

    bool wasOnline = entry->bleHealth.online;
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
    if (status == BleStatus::Ready)
    {
        if (latencyMs)
        {
            entry->bleHealth.latencyMs = latencyMs;
        }
    }
    else
    {
        entry->bleHealth.latencyMs.reset();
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
    auto* entry = FindEntry(monitorId);
    if (!entry)
    {
        return;
    }
    ApplyBleResponseToEntry(*entry, response);
    Notify();
}

void AppState::ApplyBleResponseToEntry(MonitorEntry& entry, BleProtocol::Response const& response)
{
    auto now = std::chrono::steady_clock::now();
    bool isActive = (ActiveEntry() == &entry);

    if (response.source)
    {
        entry.currentSource = *response.source;
    }
    if (response.backlight && !(isActive && m_draggingBacklight) && now >= entry.backlightHoldUntil)
    {
        entry.lastKnownBacklight = *response.backlight;
        entry.backlight = *response.backlight;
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
    if (!m_initialized)
    {
        m_initialized = true;
        for (auto const& entry : m_monitors)
        {
            StartEntry(entry);
        }
        Notify();
        return;
    }

    auto now = std::chrono::steady_clock::now();
    for (auto const& entry : m_monitors)
    {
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
                if (entry->lastAdbProbeAt != std::chrono::steady_clock::time_point{} &&
                    (now - entry->lastAdbProbeAt) < kStandbyAdbProbeInterval)
                {
                    continue;
                }
                ProbeAdbForEntry(entry, false);
            }
            else
            {
                ProbeAdbForEntry(entry, entry->selection.primary != BleProtocol::TransportKind::Bluetooth || !fromTimer);
            }
        }
    }
}

void AppState::ProbeAdbForEntry(std::shared_ptr<MonitorEntry> const& entry, bool fullSync)
{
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
    uint64_t volumeRev = entry->volumeRevision;
    bool needDeploy = !entry->jarReady && fullSync;
    auto self = shared_from_this();

    try
    {
        std::thread([self, entry, address, generation, volumeRev, needDeploy, fullSync] {
            bool adbFound = false;
            Adb::ProbeResult probe{};
            std::optional<int> source;
            std::optional<std::pair<int, int>> volume;
            std::optional<int> backlight;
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
                        pictureState = DevicePicture::ReadPictureMode(address, needDeploy);
                        dimming = DevicePicture::ReadLocalDimming(address, needDeploy);
                    }
                }
            }
            catch (...)
            {
            }

            self->Post([self, entry, generation, volumeRev, adbFound, probe, source, volume, backlight, pictureState, dimming, deployed, fullSync] {
                entry->adbPolling = false;
                if (entry->connectionGeneration != generation)
                {
                    return;
                }

                entry->adbMissing = !adbFound;
                entry->adbHealth.configured = entry->profile.HasValidAdb();
                entry->adbHealth.online = adbFound && probe.online;
                entry->adbHealth.latencyMs = (adbFound && probe.online) ? probe.latencyMs : std::nullopt;
                entry->adbError = (adbFound && !probe.online) ? probe.errorDetail : std::wstring{};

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
                        if (source)
                        {
                            entry->currentSource = source;
                        }
                        if (backlight && !(isActive && self->m_draggingBacklight) && now >= entry->backlightHoldUntil)
                        {
                            entry->backlight = *backlight;
                            entry->lastKnownBacklight = *backlight;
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
                    }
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
    m_initialized = true;

    // 强制重新加载全部显示器配置，并对所有条目按最新配置启动
    m_syncInputSwitch = Config::SyncInputSwitch();
    auto profiles = Config::LoadMonitors();
    for (auto const& old : m_monitors)
    {
        StopEntry(old);
    }
    m_monitors.clear();

    for (auto const& profile : profiles)
    {
        auto entry = std::make_shared<MonitorEntry>();
        entry->profile = profile;
        m_monitors.push_back(entry);
    }

    auto selectedId = Config::SelectedMonitorId();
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

    for (auto const& entry : m_monitors)
    {
        StartEntry(entry);
    }
    Notify();
}

void AppState::SwitchSource(int sourceId)
{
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

void AppState::SwitchSourceForEntry(std::shared_ptr<MonitorEntry> const& entry, int sourceId)
{
    if (!entry->selection.primary) return;

    if (*entry->selection.primary == BleProtocol::TransportKind::Bluetooth && m_bleManager)
    {
        uint64_t generation = entry->connectionGeneration;
        auto weakSelf = weak_from_this();
        auto dispatch = m_dispatch;
        m_bleManager->Send(entry->profile.id, BleProtocol::Command::Source(sourceId),
            [weakSelf, entry, generation, sourceId, dispatch](
                std::optional<BleProtocol::Response> const& resp,
                std::optional<int>) {
                bool hasResp = resp.has_value();
                BleProtocol::Response value = resp.value_or(BleProtocol::Response{});
                dispatch([weakSelf, entry, generation, sourceId, hasResp, value] {
                    auto self = weakSelf.lock();
                    if (!self || entry->connectionGeneration != generation) return;
                    if (hasResp)
                    {
                        if (value.ok)
                        {
                            entry->bleError.clear();
                            entry->currentSource = value.source.value_or(sourceId);
                        }
                        else
                        {
                            entry->bleError = L"显示器未应用蓝牙切源指令";
                        }
                        self->Notify();
                    }
                    else if (entry->adbHealth.online)
                    {
                        // 蓝牙主通道失败，即时故障转移到在线 ADB 热备通道
                        self->MarkPrimaryFailed(*entry, BleProtocol::TransportKind::Bluetooth);
                        self->SwitchSourceViaAdb(entry, sourceId, false);
                    }
                });
            });
    }
    else
    {
        SwitchSourceViaAdb(entry, sourceId, entry->bleHealth.online);
    }
}

void AppState::SwitchSourceViaAdb(std::shared_ptr<MonitorEntry> const& entry, int sourceId, bool allowBleFallback)
{
    auto addressOpt = entry->profile.NormalizedAdbAddress();
    if (!addressOpt) return;
    std::wstring address = *addressOpt;
    uint64_t generation = entry->connectionGeneration;
    auto self = shared_from_this();

    try
    {
        std::thread([self, entry, address, generation, sourceId, allowBleFallback] {
            try
            {
                auto probe = Adb::Probe(address);
                if (!probe.online)
                {
                    self->Post([self, entry, generation, sourceId, allowBleFallback] {
                        if (entry->connectionGeneration != generation) return;
                        self->MarkPrimaryFailed(*entry, BleProtocol::TransportKind::Adb);
                        if (allowBleFallback && entry->bleHealth.online)
                        {
                            self->SwitchSourceForEntry(entry, sourceId);
                        }
                    });
                    return;
                }

                Adb::Shell(address, L"am force-stop com.xiaomi.mitv.tvplayer");
                Adb::Shell(address,
                    std::wstring(L"am start -a com.xiaomi.mitv.tvplayer.EXTSRC_PLAY "
                                 L"-n com.xiaomi.mitv.tvplayer/.ExternalSourceActivity "
                                 L"--ei input ") +
                    std::to_wstring(sourceId) + L" -f 0x10000000");
                std::this_thread::sleep_for(std::chrono::milliseconds(1000));

                auto raw = Adb::Shell(address, L"settings get global mitv.tvplayer.hdmi.last.source");
                auto parsed = raw ? Util::ParseInt(*raw) : std::nullopt;
                self->Post([self, entry, generation, probe, parsed, sourceId] {
                    if (entry->connectionGeneration != generation) return;
                    entry->adbHealth.latencyMs = probe.latencyMs;
                    entry->currentSource = parsed.value_or(sourceId);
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
    m_draggingVolume = false;
    m_volumeAccelerator.Reset();
    if (auto* entry = ActiveEntry())
    {
        entry->volumeHoldUntil = std::chrono::steady_clock::now() + kVolumeHoldAfterRelease;
    }
    ApplyVolume(target);
}

void AppState::HandleVolumeKey(VolumeKeyAction action)
{
    if (!CanCaptureVolumeKeys()) return;
    auto* entry = ActiveEntry();
    if (!entry) return;

    if (action.key == VolumeKey::Mute)
    {
        m_volumeAccelerator.Reset();
        ToggleMute();
    }
    else
    {
        int direction = action.key == VolumeKey::Up ? 1 : -1;
        double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        auto step = m_volumeAccelerator.Next(direction, action.repeat, now);
        if (!step) return;
        int current = (entry->muted && entry->selection.primary == BleProtocol::TransportKind::Adb)
            ? entry->restoreVolume
            : entry->lastKnownVolume;
        ApplyVolume(current + direction * *step, std::chrono::milliseconds(350));
    }
    if (OnVolumeKeyFeedback) OnVolumeKeyFeedback();
}

void AppState::ApplyVolume(int target, std::chrono::milliseconds debounce)
{
    auto* raw = ActiveEntry();
    if (!raw || raw->lastKnownVolume < 0 || !raw->selection.primary) return;

    std::shared_ptr<MonitorEntry> entry;
    for (auto const& candidate : m_monitors)
    {
        if (candidate.get() == raw)
        {
            entry = candidate;
            break;
        }
    }
    if (!entry) return;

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
    auto* raw = ActiveEntry();
    if (!raw || !raw->selection.primary) return;

    raw->backlightHoldUntil = std::chrono::steady_clock::now() + kBacklightHoldAfterSet;
    if (raw->lastKnownBacklight < 0 || target == raw->lastKnownBacklight)
    {
        return;
    }

    std::shared_ptr<MonitorEntry> entry;
    for (auto const& candidate : m_monitors)
    {
        if (candidate.get() == raw)
        {
            entry = candidate;
            break;
        }
    }
    if (!entry) return;

    // 0 为软熄屏（需新版 APK；旧版返回 invalid_argument 时自动回退 ADB）
    int predicted = std::clamp(target, 0, 100);
    if (predicted >= 1) entry->lastKnownBacklight = predicted;
    entry->backlight = predicted;
    Notify();

    if (*entry->selection.primary == BleProtocol::TransportKind::Bluetooth && m_bleManager)
    {
        uint64_t generation = entry->connectionGeneration;
        auto weakSelf = weak_from_this();
        auto dispatch = m_dispatch;
        m_bleManager->Send(entry->profile.id, BleProtocol::Command::Backlight(predicted),
            [weakSelf, entry, generation, predicted, dispatch](
                std::optional<BleProtocol::Response> const& resp,
                std::optional<int>) {
                bool hasResp = resp.has_value();
                BleProtocol::Response value = resp.value_or(BleProtocol::Response{});
                dispatch([weakSelf, entry, generation, predicted, hasResp, value] {
                    auto self = weakSelf.lock();
                    if (!self || entry->connectionGeneration != generation) return;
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
                        if (!(isActive && self->m_draggingBacklight) && value.backlight)
                        {
                            if (*value.backlight >= 1) entry->lastKnownBacklight = *value.backlight;
                            entry->backlight = *value.backlight;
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
    auto* raw = ActiveEntry();
    if (!raw || !raw->selection.primary) return;

    std::shared_ptr<MonitorEntry> entry;
    for (auto const& candidate : m_monitors)
    {
        if (candidate.get() == raw)
        {
            entry = candidate;
            break;
        }
    }
    if (!entry) return;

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
                    entry->adbHealth.latencyMs = probe.latencyMs;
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
                    entry->adbHealth.latencyMs = probe.latencyMs;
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
