#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "BleClient.h"
#include "BleProtocol.h"
#include "Config.h"
#include "TrayProtocol.h"
#include "VolumeKeyPolicy.h"
#include "VolumeSyncQueue.h"

// 多显示器 + BLE/ADB 双通道主备状态协调器。
// 约定：所有状态变更都发生在托盘线程；后台线程只使用传入的快照，结果通过消息队列回到托盘线程落状态。
class AppState : public std::enable_shared_from_this<AppState>
{
public:
    using Dispatch = std::function<void(std::function<void()>)>;
    explicit AppState(Dispatch dispatch);
    ~AppState();

    AppState(AppState const&) = delete;
    AppState& operator=(AppState const&) = delete;

    TrayProtocol::Snapshot Snapshot() const;
    void CancelDrags();

    void AddChangeHandler(std::function<void()> handler);

    bool Online() const;
    bool AdbMissing() const;
    bool Configured() const;
    std::optional<int> CurrentSource() const;
    double Volume() const;
    double VolumeMax() const;
    double Backlight() const;
    bool Muted() const;
    bool CanCaptureVolumeKeys() const;
    std::wstring CurrentSourceName() const;
    std::wstring TrayTooltip() const;

    void SelectMonitor(int index);
    void Refresh(bool fromTimer = false);
    void DeviceChanged();
    void HandleVolumeKey(VolumeKeyAction action);
    void ResetVolumeAcceleration() { m_volumeAccelerator.Reset(); }
    std::function<void()> OnVolumeKeyFeedback;

    void SwitchSource(int sourceId);

    void BeginVolumeDrag();
    void SetVolume(int target);

    void BeginBacklightDrag();
    void SetBacklight(int target);

    void ToggleMute();

    // 画面模式（modeIndex: 0=标准 1=游戏 2=电影，按当前 SDR/HDR 自动选择目标值）与 MiniLED 精密控光（0=关 1=低 2=中 3=高）。
    // 主通道为 BLE 时旧版 APK 返回 unknown_command 会透明回退 ADB（BLE 保持在线）。
    void SetPictureMode(int modeIndex);
    void SetLocalDimming(int level);

    // 多屏同步切源：开启且配置 >= 2 台显示器时，SwitchSource 并发对所有在线显示器切源
    bool SyncInputSwitch() const { return m_syncInputSwitch; }
    void SetSyncInputSwitch(bool enabled);

    // 当前选中显示器 BLE 鉴权失败且配置了有效无线 ADB 时，一键从显示器同步/修复 Token 并重连 BLE
    bool CanRepairBleViaAdb() const;
    void RepairBleAuthViaAdb();

private:
    struct MonitorEntry : public std::enable_shared_from_this<MonitorEntry>
    {
        Config::MonitorProfile profile;
        uint64_t connectionGeneration{ 0 };

        BleProtocol::TransportHealth bleHealth;
        BleProtocol::TransportHealth adbHealth;
        BleProtocol::TransportSelection selection;

        BleStatus bleStatus{ BleStatus::Stopped };
        std::wstring bleError;
        bool adbMissing{ false };
        std::wstring adbError;

        std::optional<int> currentSource;
        double volume{ 0 };
        double volumeMax{ 100 };
        double backlight{ 0 };

        // 画面模式 / 精密控光（pictureMode: -1=Unknown 0=标准 1=游戏 2=电影；localDimming: -1=Unknown 0..3）
        int pictureMode{ -1 };
        int rawPictureMode{ -1 };
        bool isHdr{ false };
        int localDimming{ -1 };
        std::chrono::steady_clock::time_point pictureHoldUntil{};
        std::chrono::steady_clock::time_point dimmingHoldUntil{};

        // BLE 鉴权一键修复
        bool bleRepairing{ false };
        std::wstring bleRepairMessage;

        int lastKnownVolume{ -1 };
        int lastKnownBacklight{ -1 };
        bool jarReady{ false };
        bool muted{ false };
        int restoreVolume{ 1 };
        uint64_t volumeRevision{ 0 };

        std::unique_ptr<VolumeSyncQueue> adbVolumeQueue;
        bool bleVolumeInFlight{ false };
        std::optional<int> pendingBleVolume;
        uint64_t bleDebounceToken{ 0 };

        std::chrono::steady_clock::time_point volumeHoldUntil{};
        std::chrono::steady_clock::time_point backlightHoldUntil{};
        std::chrono::steady_clock::time_point lastAdbProbeAt{};
        std::atomic<bool> adbPolling{ false };
    };

    MonitorEntry* ActiveEntry();
    MonitorEntry const* ActiveEntry() const;
    MonitorEntry* FindEntry(std::string const& monitorId);

    void Post(std::function<void()> callback);
    void Notify();
    void ReloadProfiles();
    void StartEntry(std::shared_ptr<MonitorEntry> const& entry);
    void StopEntry(std::shared_ptr<MonitorEntry> const& entry);
    void EnsureBleManager();

    void RecomputeRouting(MonitorEntry& entry, std::optional<BleProtocol::TransportKind> failedPrimary = std::nullopt);
    void MarkPrimaryFailed(MonitorEntry& entry, BleProtocol::TransportKind kind);
    static std::wstring FormatStatusSummary(MonitorEntry const& entry);

    void HandleBleStatus(std::string const& monitorId, BleStatus status, std::optional<int> latencyMs);
    void HandleBleIdentify(std::string const& monitorId, std::optional<std::string> const& deviceId, std::string const& bleAddress);
    void HandleBleState(std::string const& monitorId, BleProtocol::Response const& response);
    void ApplyBleResponseToEntry(MonitorEntry& entry, BleProtocol::Response const& response);

    void ProbeAdbForEntry(std::shared_ptr<MonitorEntry> const& entry, bool fullSync);
    void SwitchSourceForEntry(std::shared_ptr<MonitorEntry> const& entry, int sourceId);
    void SwitchSourceViaAdb(std::shared_ptr<MonitorEntry> const& entry, int sourceId, bool allowBleFallback);
    void SetBacklightViaAdb(std::shared_ptr<MonitorEntry> const& entry, int predicted, bool allowBleFallback);

    std::shared_ptr<MonitorEntry> ActiveEntryShared() const;
    static void ApplyPictureRaw(MonitorEntry& entry, int raw);
    void RequestBleState(std::shared_ptr<MonitorEntry> const& entry);
    void SetPictureModeForEntry(std::shared_ptr<MonitorEntry> const& entry, int modeIndex);
    void SetPictureModeViaAdb(std::shared_ptr<MonitorEntry> const& entry, int modeIndex, bool allowBleFallback);
    void SetLocalDimmingForEntry(std::shared_ptr<MonitorEntry> const& entry, int level);
    void SetLocalDimmingViaAdb(std::shared_ptr<MonitorEntry> const& entry, int level, bool allowBleFallback);

    void ApplyVolume(int target, std::chrono::milliseconds debounce = {});
    void EnqueueAdbVolume(std::shared_ptr<MonitorEntry> const& entry, int target, std::chrono::milliseconds debounce);
    void EnqueueBleVolume(std::shared_ptr<MonitorEntry> const& entry, int target, std::chrono::milliseconds debounce);
    void DispatchNextBleVolume(std::shared_ptr<MonitorEntry> const& entry);
    void SendBleVolume(std::shared_ptr<MonitorEntry> const& entry, uint64_t generation, int target, bool showOsd);
    void SendBleMute(std::shared_ptr<MonitorEntry> const& entry, uint64_t generation, bool showOsd);

    Dispatch m_dispatch;
    std::vector<std::function<void()>> m_handlers;

    std::unique_ptr<BleManager> m_bleManager;
    std::vector<std::shared_ptr<MonitorEntry>> m_monitors;
    int m_selectedIndex{ 0 };
    bool m_initialized{ false };
    bool m_syncInputSwitch{ false };

    bool m_draggingVolume{ false };
    bool m_draggingBacklight{ false };
    VolumeStepAccelerator m_volumeAccelerator;
};
