#include "pch.h"

#include "BleClient.h"
#include "Adb.h"
#include "AppLogger.h"
#include "Config.h"
#include "Device.h"
#include "Log.h"
#include "Util.h"

#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Devices.Radios.h>
#include <winrt/Windows.Storage.Streams.h>

namespace
{
    using namespace winrt::Windows::Devices::Bluetooth;
    using namespace winrt::Windows::Devices::Bluetooth::Advertisement;
    using namespace winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
    using namespace winrt::Windows::Devices::Radios;
    using namespace winrt::Windows::Foundation;
    using namespace winrt::Windows::Storage::Streams;

    constexpr winrt::guid kServiceGuid{ 0x7E3A0001, 0x9B4C, 0x4F12, { 0xA8, 0xD5, 0x6C, 0x1E, 0x2B, 0x3A, 0x4D, 0x00 } };
    constexpr winrt::guid kCommandGuid{ 0x7E3A0002, 0x9B4C, 0x4F12, { 0xA8, 0xD5, 0x6C, 0x1E, 0x2B, 0x3A, 0x4D, 0x00 } };
    constexpr winrt::guid kResponseGuid{ 0x7E3A0003, 0x9B4C, 0x4F12, { 0xA8, 0xD5, 0x6C, 0x1E, 0x2B, 0x3A, 0x4D, 0x00 } };

    constexpr auto kScanTimeout = std::chrono::seconds(10);
    constexpr auto kConnectTimeout = std::chrono::seconds(8);
    constexpr auto kCommandTimeout = std::chrono::seconds(5);
    constexpr auto kPeriodicPingInterval = std::chrono::seconds(30);

    struct ScopedMtaApartment
    {
        bool initialized{ false };

        ScopedMtaApartment() noexcept
        {
            try
            {
                winrt::init_apartment(winrt::apartment_type::multi_threaded);
                initialized = true;
            }
            catch (...)
            {
                initialized = false;
            }
        }

        ~ScopedMtaApartment() noexcept
        {
            if (initialized)
            {
                try
                {
                    winrt::uninit_apartment();
                }
                catch (...)
                {
                }
            }
        }
    };

    struct AsyncWaitBox
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool done{ false };
    };

    template <typename T>
    std::optional<T> AwaitWithTimeout(
        IAsyncOperation<T> const& op,
        std::chrono::milliseconds timeout,
        std::atomic<bool> const& cancelled)
    {
        if (!op)
        {
            return std::nullopt;
        }
        auto box = std::make_shared<AsyncWaitBox>();
        try
        {
            op.Completed([box](IAsyncOperation<T> const&, AsyncStatus) noexcept {
                std::lock_guard<std::mutex> lock(box->mutex);
                box->done = true;
                box->cv.notify_all();
            });
        }
        catch (...)
        {
            return std::nullopt;
        }

        auto deadline = std::chrono::steady_clock::now() + timeout;
        {
            std::unique_lock<std::mutex> lock(box->mutex);
            while (!box->done)
            {
                if (cancelled.load())
                {
                    lock.unlock();
                    try { op.Cancel(); } catch (...) {}
                    return std::nullopt;
                }
                auto now = std::chrono::steady_clock::now();
                if (now >= deadline)
                {
                    lock.unlock();
                    try { op.Cancel(); } catch (...) {}
                    return std::nullopt;
                }
                auto waitSlice = std::min<std::chrono::milliseconds>(
                    std::chrono::milliseconds(50),
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now) + std::chrono::milliseconds(1));
                box->cv.wait_for(lock, waitSlice);
            }
        }

        if (cancelled.load())
        {
            return std::nullopt;
        }
        try
        {
            if (op.Status() == AsyncStatus::Completed)
            {
                return op.GetResults();
            }
        }
        catch (...)
        {
        }
        return std::nullopt;
    }

    std::vector<uint8_t> BufferToBytes(IBuffer const& buffer)
    {
        if (!buffer)
        {
            return {};
        }
        uint32_t length = buffer.Length();
        if (length == 0)
        {
            return {};
        }
        std::vector<uint8_t> out(length);
        auto reader = DataReader::FromBuffer(buffer);
        reader.ReadBytes(winrt::array_view<uint8_t>(out));
        return out;
    }

    IBuffer BytesToBuffer(uint8_t const* data, size_t length)
    {
        DataWriter writer;
        if (length > 0)
        {
            writer.WriteBytes(winrt::array_view<uint8_t const>(
                data,
                data + static_cast<uint32_t>(length)));
        }
        return writer.DetachBuffer();
    }

    BleStatus MapBluetoothError(BluetoothError error) noexcept
    {
        switch (error)
        {
        case BluetoothError::RadioNotAvailable:
        case BluetoothError::DisabledByUser:
            return BleStatus::PoweredOff;
        case BluetoothError::DisabledByPolicy:
        case BluetoothError::ConsentRequired:
            return BleStatus::PermissionDenied;
        case BluetoothError::NotSupported:
        case BluetoothError::TransportNotSupported:
            return BleStatus::Unavailable;
        default:
            return BleStatus::Waiting;
        }
    }

    BleStatus ProbeAdapterStatus(std::atomic<bool> const& cancelled)
    {
        try
        {
            auto adapterOpt = AwaitWithTimeout(BluetoothAdapter::GetDefaultAsync(), std::chrono::seconds(3), cancelled);
            if (cancelled.load())
            {
                return BleStatus::Stopped;
            }
            if (!adapterOpt || !*adapterOpt)
            {
                return BleStatus::Unavailable;
            }
            if (!adapterOpt->IsLowEnergySupported())
            {
                return BleStatus::Unavailable;
            }
            auto radioOpt = AwaitWithTimeout(adapterOpt->GetRadioAsync(), std::chrono::seconds(3), cancelled);
            if (radioOpt && *radioOpt)
            {
                auto state = radioOpt->State();
                if (state == RadioState::Off)
                {
                    return BleStatus::PoweredOff;
                }
                if (state == RadioState::Disabled)
                {
                    return BleStatus::PermissionDenied;
                }
            }
            return BleStatus::Scanning;
        }
        catch (...)
        {
            return BleStatus::Unavailable;
        }
    }
}

wchar_t const* BleStatusLabel(BleStatus status) noexcept
{
    switch (status)
    {
    case BleStatus::Stopped:
    case BleStatus::Waiting:
        return L"等待蓝牙";
    case BleStatus::Unavailable:
        return L"蓝牙不可用";
    case BleStatus::PoweredOff:
        return L"蓝牙已关闭";
    case BleStatus::PermissionDenied:
        return L"未授权蓝牙访问";
    case BleStatus::Scanning:
        return L"正在搜索显示器";
    case BleStatus::Connecting:
        return L"正在连接显示器";
    case BleStatus::Authenticating:
        return L"正在验证 Token";
    case BleStatus::Ready:
        return L"蓝牙已连接";
    case BleStatus::Retrying:
        return L"等待蓝牙重连";
    case BleStatus::AuthFailed:
        return L"蓝牙 Token 验证失败，请核对显示器上的 Token";
    case BleStatus::InvalidToken:
        return L"蓝牙 Token 格式无效";
    }
    return L"等待蓝牙";
}

struct BleManager::Impl : public std::enable_shared_from_this<BleManager::Impl>
{
    struct PendingCommand
    {
        BleProtocol::Command command;
        std::string encoded;
        std::function<void(std::optional<BleProtocol::Response>, std::optional<int>)> completion;
        std::shared_ptr<BleProtocol::HandoffTicket> handoff{};
    };

    struct ConnectionNotifyBridge
    {
        std::mutex mutex;
        std::condition_variable cv;
        BleProtocol::LineBuffer lineBuffer;
        std::deque<BleProtocol::Response> responses;
        bool protocolFailed{ false };
        bool disconnected{ false };
    };

    struct Session : public std::enable_shared_from_this<Session>
    {
        std::string monitorId;
        BleTarget target;
        std::string authPayload;
        std::atomic<bool> stopped{ false };

        std::mutex mutex;
        std::condition_variable cv;
        BleStatus status{ BleStatus::Stopped };
        std::optional<int> latencyMs;
        std::deque<PendingCommand> queue;
        uint64_t readyGeneration{};
        std::string authenticatedDeviceId;
        bool wakeRequested{ false };
        // 健康在线（Ready 主循环内）：Reconnect 不得无故打断；退避重置请求由 Reconnect / ReconnectAll 置位
        std::atomic<bool> ready{ false };
        std::atomic<bool> resetBackoffRequested{ false };
        std::thread worker;
    };

    mutable std::mutex mutex;
    std::condition_variable scanCv;

    std::unordered_map<std::string, std::shared_ptr<Session>> sessions;
    std::unordered_map<uint64_t, std::string> claimedAddresses; // bluetoothAddress -> monitorId
    std::unordered_map<uint64_t, BleProtocol::DiscoveredBleDevice> discovered;
    std::unordered_set<uint64_t> knownServiceAddresses;
    uint64_t lastDiscoveredPruneMs{ 0 };

    bool userDiscovering{ false };
    int activeScanWaiters{ 0 };
    bool watcherRunning{ false };
    BluetoothLEAdvertisementWatcher watcher{ nullptr };
    winrt::event_token receivedToken{};
    winrt::event_token stoppedToken{};

    std::function<void(std::string const&, BleStatus, std::optional<int>)> onStatus;
    std::function<void(std::string const&, std::optional<std::string> const&, std::string const&)> onIdentify;
    std::function<void(std::string const&, BleProtocol::Response const&)> onState;
    std::function<void(std::vector<BleProtocol::DiscoveredBleDevice> const&)> onDiscoveryUpdate;
    std::function<void(BleStatus)> onCentralStateChange;

    void EmitStatus(std::shared_ptr<Session> const& session, BleStatus newStatus, std::optional<int> newLatency)
    {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(session->mutex);
            if (session->status != newStatus || session->latencyMs != newLatency)
            {
                session->status = newStatus;
                session->latencyMs = newLatency;
                changed = true;
            }
        }
        if (!changed)
        {
            return;
        }
        std::function<void(std::string const&, BleStatus, std::optional<int>)> cb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            cb = onStatus;
        }
        if (cb)
        {
            cb(session->monitorId, newStatus, newLatency);
        }
    }

    void EmitIdentify(std::string const& monitorId, std::optional<std::string> const& deviceId, std::string const& bleAddress)
    {
        std::function<void(std::string const&, std::optional<std::string> const&, std::string const&)> cb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            cb = onIdentify;
        }
        if (cb)
        {
            cb(monitorId, deviceId, bleAddress);
        }
    }

    void EmitState(std::string const& monitorId, BleProtocol::Response const& response)
    {
        std::function<void(std::string const&, BleProtocol::Response const&)> cb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            cb = onState;
        }
        if (cb)
        {
            cb(monitorId, response);
        }
    }

    void EmitCentralState(BleStatus centralStatus)
    {
        std::function<void(BleStatus)> cb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            cb = onCentralStateChange;
        }
        if (cb)
        {
            cb(centralStatus);
        }
    }

    void EmitDiscoverySnapshotLocked(std::vector<BleProtocol::DiscoveredBleDevice>& outSorted,
        std::function<void(std::vector<BleProtocol::DiscoveredBleDevice> const&)>& outCallback)
    {
        outCallback = onDiscoveryUpdate;
        if (!outCallback)
        {
            return;
        }
        outSorted.clear();
        outSorted.reserve(discovered.size());
        for (auto const& kv : discovered)
        {
            outSorted.push_back(kv.second);
        }
        std::sort(outSorted.begin(), outSorted.end(), [](auto const& a, auto const& b) {
            if (a.rssi != b.rssi) return a.rssi > b.rssi;
            return a.bluetoothAddress < b.bluetoothAddress;
        });
    }

    struct DetachedWatcher
    {
        BluetoothLEAdvertisementWatcher instance{ nullptr };
        winrt::event_token received{};
        winrt::event_token stopped{};

        // 必须在释放 Impl::mutex 之后调用：WinRT 事件注销会同步等待正在回调的 MTA 线程返回，
        // 而 HandleAdvertisement / HandleWatcherStopped 内部会获取 Impl::mutex，持锁注销必死锁。
        void Cleanup() noexcept
        {
            if (!instance)
            {
                return;
            }
            try
            {
                instance.Stop();
            }
            catch (...)
            {
            }
            try
            {
                instance.Received(received);
            }
            catch (...)
            {
            }
            try
            {
                instance.Stopped(stopped);
            }
            catch (...)
            {
            }
            instance = nullptr;
        }
    };

    DetachedWatcher DetachWatcherLocked() noexcept
    {
        DetachedWatcher detached;
        detached.instance = std::move(watcher);
        detached.received = receivedToken;
        detached.stopped = stoppedToken;
        watcher = nullptr;
        receivedToken = {};
        stoppedToken = {};
        watcherRunning = false;
        return detached;
    }

    DetachedWatcher ReconcileWatcherLocked()
    {
        bool needWatcher = userDiscovering || activeScanWaiters > 0;
        if (!needWatcher)
        {
            return DetachWatcherLocked();
        }
        if (watcherRunning && watcher)
        {
            return {};
        }

        auto stale = DetachWatcherLocked();
        try
        {
            BluetoothLEAdvertisementWatcher created;
            created.ScanningMode(BluetoothLEScanningMode::Active);
            std::weak_ptr<Impl> weakSelf = shared_from_this();

            auto recTok = created.Received([weakSelf](
                BluetoothLEAdvertisementWatcher const&,
                BluetoothLEAdvertisementReceivedEventArgs const& args) {
                if (auto self = weakSelf.lock())
                {
                    self->HandleAdvertisement(args);
                }
            });

            auto stopTok = created.Stopped([weakSelf](
                BluetoothLEAdvertisementWatcher const& sender,
                BluetoothLEAdvertisementWatcherStoppedEventArgs const& args) {
                if (auto self = weakSelf.lock())
                {
                    self->HandleWatcherStopped(sender, args);
                }
            });

            created.Start();
            watcher = std::move(created);
            receivedToken = recTok;
            stoppedToken = stopTok;
            watcherRunning = true;
        }
        catch (...)
        {
            watcherRunning = false;
        }
        return stale;
    }

    void HandleWatcherStopped(
        BluetoothLEAdvertisementWatcher const& sender,
        BluetoothLEAdvertisementWatcherStoppedEventArgs const& args)
    {
        BleStatus mapped = BleStatus::Waiting;
        try
        {
            auto err = args.Error();
            if (err != BluetoothError::Success)
            {
                mapped = MapBluetoothError(err);
            }
        }
        catch (...)
        {
            mapped = BleStatus::Unavailable;
        }

        bool isCurrentWatcher = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (watcher && watcher == sender)
            {
                watcherRunning = false;
                isCurrentWatcher = true;
            }
        }
        if (isCurrentWatcher && mapped != BleStatus::Waiting)
        {
            EmitCentralState(mapped);
        }
    }

    void HandleAdvertisement(BluetoothLEAdvertisementReceivedEventArgs const& args)
    {
        uint64_t address = 0;
        int rssi = -99;
        std::string localName;
        bool hasMonitorService = false;
        std::optional<std::string> advDeviceId;

        try
        {
            address = args.BluetoothAddress();
            if (address == 0)
            {
                return;
            }
            rssi = BleProtocol::NormalizeRssi(static_cast<int>(args.RawSignalStrengthInDBm()));
            auto adv = args.Advertisement();
            if (!adv)
            {
                return;
            }
            localName = Util::WideToUtf8(std::wstring_view(adv.LocalName()));

            for (winrt::guid const& uuid : adv.ServiceUuids())
            {
                if (uuid == kServiceGuid)
                {
                    hasMonitorService = true;
                    break;
                }
            }

            for (auto const& section : adv.DataSections())
            {
                uint8_t dataType = section.DataType();
                auto bytes = BufferToBytes(section.Data());
                if (bytes.empty()) continue;

                if (BleProtocol::AdSectionContainsMonitorService(dataType, bytes.data(), bytes.size()))
                {
                    hasMonitorService = true;
                }
                if (auto extracted = BleProtocol::ExtractDeviceIdFromAdSection(dataType, bytes.data(), bytes.size()))
                {
                    advDeviceId = std::move(*extracted);
                    hasMonitorService = true;
                }
            }
        }
        catch (...)
        {
            return;
        }

        std::vector<BleProtocol::DiscoveredBleDevice> snapshot;
        std::function<void(std::vector<BleProtocol::DiscoveredBleDevice> const&)> discoveryCb;

        {
            std::lock_guard<std::mutex> lock(mutex);
            if (hasMonitorService)
            {
                knownServiceAddresses.insert(address);
            }
            else if (knownServiceAddresses.find(address) == knownServiceAddresses.end())
            {
                return;
            }

            uint64_t const nowMs = static_cast<uint64_t>(GetTickCount64());
            BleProtocol::DiscoveredBleDevice incoming;
            incoming.bluetoothAddress = address;
            incoming.deviceId = advDeviceId;
            incoming.name = std::move(localName);
            incoming.rssi = rssi;
            incoming.lastSeenMs = nowMs;

            auto it = discovered.find(address);
            BleProtocol::DiscoveredBleDevice merged =
                incoming.MergedOver(it != discovered.end() ? &it->second : nullptr);
            discovered[address] = std::move(merged);

            if (lastDiscoveredPruneMs == 0 ||
                (nowMs > lastDiscoveredPruneMs && (nowMs - lastDiscoveredPruneMs) >= 10000ULL))
            {
                lastDiscoveredPruneMs = nowMs;
                BleProtocol::PruneStaleDiscoveredDevices(discovered, nowMs);
            }

            scanCv.notify_all();
            if (userDiscovering)
            {
                EmitDiscoverySnapshotLocked(snapshot, discoveryCb);
            }
        }

        if (discoveryCb)
        {
            discoveryCb(snapshot);
        }
    }

    bool IsAddressClaimedByOtherLocked(uint64_t address, std::string const& monitorId) const
    {
        auto it = claimedAddresses.find(address);
        return it != claimedAddresses.end() && it->second != monitorId;
    }

    bool IsDeviceIdReservedByOtherLocked(std::string const& deviceId, std::string const& monitorId) const
    {
        if (deviceId.empty())
        {
            return false;
        }
        for (auto const& kv : sessions)
        {
            if (kv.first != monitorId && kv.second && kv.second->target.deviceId == deviceId)
            {
                return true;
            }
        }
        return false;
    }

    std::optional<uint64_t> MatchDiscoveredForSessionLocked(
        BleTarget const& target,
        uint64_t minLastSeenMs,
        std::unordered_set<uint64_t> const& rejected,
        std::unordered_map<uint64_t, uint64_t> const& recentlyFailedAddresses,
        uint64_t nowMs) const
    {
        auto preferredAddr = BleProtocol::ParseBluetoothAddress(target.bleAddress);
        return BleProtocol::SelectDiscoveredBleAddress(
            discovered,
            target.deviceId,
            preferredAddr,
            minLastSeenMs,
            rejected,
            [this, &target](uint64_t addr) {
                return IsAddressClaimedByOtherLocked(addr, target.monitorId);
            },
            [this, &target](std::string const& devId) {
                return IsDeviceIdReservedByOtherLocked(devId, target.monitorId);
            },
            recentlyFailedAddresses,
            nowMs);
    }

    static bool WriteCommandChunks(
        GattCharacteristic const& commandChar,
        std::string const& payload,
        size_t maxChunkSize,
        std::atomic<bool> const& cancelled,
        std::chrono::steady_clock::time_point until)
    {
        size_t chunkCap = std::max<size_t>(20, maxChunkSize);
        size_t offset = 0;
        while (offset < payload.size())
        {
            size_t len = std::min<size_t>(chunkCap, payload.size() - offset);
            IBuffer buffer = BytesToBuffer(
                reinterpret_cast<uint8_t const*>(payload.data() + offset),
                len);
            auto budget = std::chrono::duration_cast<std::chrono::milliseconds>(kCommandTimeout);
            if (until != std::chrono::steady_clock::time_point::max())
                budget = (std::min)(budget, std::chrono::duration_cast<std::chrono::milliseconds>(
                    until - std::chrono::steady_clock::now()));
            if (cancelled.load() || budget.count() <= 0) return false;
            auto statusOpt = AwaitWithTimeout(
                commandChar.WriteValueAsync(buffer, GattWriteOption::WriteWithResponse),
                budget,
                cancelled);
            if (!statusOpt || *statusOpt != GattCommunicationStatus::Success)
            {
                return false;
            }
            offset += len;
        }
        return true;
    }

    std::optional<std::pair<BleProtocol::Response, int>> ExecuteRoundTrip(
        std::shared_ptr<Session> const& session,
        std::shared_ptr<ConnectionNotifyBridge> const& bridge,
        GattCharacteristic const& commandChar,
        BleProtocol::CommandName expectedCmd,
        std::string const& encodedPayload,
        size_t maxChunkSize,
        std::chrono::steady_clock::time_point until = std::chrono::steady_clock::time_point::max())
    {
        auto started = std::chrono::steady_clock::now();
        if (!WriteCommandChunks(commandChar, encodedPayload, maxChunkSize, session->stopped, until))
        {
            return std::nullopt;
        }

        auto deadline = (std::min)(until, std::chrono::steady_clock::now() + kCommandTimeout);
        std::vector<BleProtocol::Response> unsolicitedStates;

        std::optional<BleProtocol::Response> matched;
        {
            std::unique_lock<std::mutex> lock(bridge->mutex);
            while (!matched)
            {
                while (!bridge->responses.empty())
                {
                    auto front = std::move(bridge->responses.front());
                    bridge->responses.pop_front();
                    if (!matched && front.cmd == expectedCmd)
                    {
                        matched = std::move(front);
                    }
                    else if (front.cmd == BleProtocol::CommandName::State && front.ok)
                    {
                        unsolicitedStates.push_back(std::move(front));
                    }
                }
                if (matched)
                {
                    break;
                }
                if (session->stopped.load() || bridge->disconnected || bridge->protocolFailed)
                {
                    return std::nullopt;
                }
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    return std::nullopt;
                }
                bridge->cv.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(50)));
            }
        }

        for (auto const& push : unsolicitedStates)
        {
            EmitState(session->monitorId, push);
        }

        auto elapsedMs = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
        return std::make_pair(std::move(*matched), std::max(1, elapsedMs));
    }

    static void FailPendingQueue(std::shared_ptr<Session> const& session)
    {
        std::deque<PendingCommand> failing;
        {
            std::lock_guard<std::mutex> lock(session->mutex);
            failing.swap(session->queue);
        }
        for (auto& item : failing)
        {
            if (item.completion)
            {
                item.completion(std::nullopt, std::nullopt);
            }
        }
    }

    static bool InterruptibleSleep(std::shared_ptr<Session> const& session, std::chrono::milliseconds duration)
    {
        std::unique_lock<std::mutex> lock(session->mutex);
        // 睡眠开始前已挂起的退避重置请求（睡眠期之外到达的 Reconnect）不得丢失：立即返回交给循环顶部消费
        if (session->resetBackoffRequested.load())
        {
            session->wakeRequested = false;
            return !session->stopped.load();
        }
        session->wakeRequested = false;
        session->cv.wait_for(lock, duration, [&session] {
            return session->stopped.load() || session->wakeRequested || session->resetBackoffRequested.load();
        });
        session->wakeRequested = false;
        return !session->stopped.load();
    }

    void RunSessionLoop(std::shared_ptr<Session> session)
    {
        ScopedMtaApartment apartment;

        if (session->authPayload.empty())
        {
            EmitStatus(session, BleStatus::InvalidToken, std::nullopt);
            return;
        }

        int currentBackoffMs = BleProtocol::kInitialRetryBackoffMs;
        bool triedPreferredDirect = false;
        std::unordered_set<uint64_t> rejectedAddresses;
        std::unordered_map<uint64_t, uint64_t> failedAddressDeprioritizeUntil;

        while (!session->stopped.load())
        {
            // 睡眠 / 扫描期间收到手动重连或系统唤醒：重置指数退避、清空临时黑名单与失败降权表；
            // 已知设备短 ID 时不盲连可能已轮换的旧 RPA，直接走新鲜广播扫描；旧版无短 ID APK 保留直连。
            if (session->resetBackoffRequested.exchange(false))
            {
                currentBackoffMs = BleProtocol::kInitialRetryBackoffMs;
                rejectedAddresses.clear();
                failedAddressDeprioritizeUntil.clear();
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    triedPreferredDirect = !session->target.deviceId.empty();
                }
            }

            // 1. 检查本机蓝牙适配器与开关状态
            BleStatus adapterState = ProbeAdapterStatus(session->stopped);
            if (session->stopped.load())
            {
                break;
            }
            if (adapterState != BleStatus::Scanning)
            {
                FailPendingQueue(session);
                EmitStatus(session, adapterState, std::nullopt);
                if (!InterruptibleSleep(session, std::chrono::seconds(3)))
                {
                    break;
                }
                continue;
            }

            // 2. 解析目标蓝牙地址（优先尝试已记住地址直连，否则启动扫描匹配短 ID）
            std::optional<uint64_t> targetAddress;
            {
                std::lock_guard<std::mutex> lock(mutex);
                auto preferred = BleProtocol::ParseBluetoothAddress(session->target.bleAddress);
                if (!triedPreferredDirect && preferred &&
                    rejectedAddresses.count(*preferred) == 0 &&
                    !IsAddressClaimedByOtherLocked(*preferred, session->monitorId))
                {
                    triedPreferredDirect = true;
                    targetAddress = *preferred;
                }
            }

            if (!targetAddress)
            {
                EmitStatus(session, BleStatus::Scanning, std::nullopt);
                uint64_t const scanStartedMs = static_cast<uint64_t>(GetTickCount64());
                auto scanDeadline = std::chrono::steady_clock::now() + kScanTimeout;
                DetachedWatcher staleOnEnter;
                DetachedWatcher staleOnExit;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    ++activeScanWaiters;
                    staleOnEnter = ReconcileWatcherLocked();
                    if (staleOnEnter.instance)
                    {
                        lock.unlock();
                        staleOnEnter.Cleanup();
                        lock.lock();
                    }
                    while (!session->stopped.load())
                    {
                        uint64_t const nowMs = static_cast<uint64_t>(GetTickCount64());
                        targetAddress = MatchDiscoveredForSessionLocked(
                            session->target,
                            scanStartedMs,
                            rejectedAddresses,
                            failedAddressDeprioritizeUntil,
                            nowMs);
                        if (targetAddress)
                        {
                            break;
                        }
                        if (std::chrono::steady_clock::now() >= scanDeadline || session->resetBackoffRequested.load())
                        {
                            break;
                        }
                        scanCv.wait_until(lock, std::min(scanDeadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(100)));
                    }
                    --activeScanWaiters;
                    staleOnExit = ReconcileWatcherLocked();
                }
                staleOnExit.Cleanup();

                if (session->stopped.load())
                {
                    break;
                }
                if (!targetAddress && session->resetBackoffRequested.load())
                {
                    continue;
                }
                if (!targetAddress)
                {
                    auto backoff = BleProtocol::ComputeRetryBackoffMs(currentBackoffMs);
                    currentBackoffMs = backoff.nextBackoffMs;
                    std::string targetDevId;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        targetDevId = session->target.deviceId;
                    }
                    MiDisplay::AppLogger::Shared().Warn(
                        "BLE scan timeout: monitorId=" + session->monitorId +
                        " deviceId=" + (targetDevId.empty() ? std::string("<none>") : targetDevId) +
                        " backoffMs=" + std::to_string(backoff.waitMs),
                        MiDisplay::LogCategory::Ble);
                    EmitStatus(session, BleStatus::Retrying, std::nullopt);
                    if (!InterruptibleSleep(session, std::chrono::milliseconds(backoff.waitMs)))
                    {
                        break;
                    }
                    continue;
                }
            }

            uint64_t connectAddr = *targetAddress;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (IsAddressClaimedByOtherLocked(connectAddr, session->monitorId))
                {
                    continue;
                }
                claimedAddresses[connectAddr] = session->monitorId;
            }

            bool immediateRetry = false;
            bool suspendAuthFailed = false;
            bool reachedReady = false;
            std::optional<std::string> backoffErrorCode;
            char const* failStage = nullptr;
            std::string const formattedConnectAddr = BleProtocol::FormatBluetoothAddress(connectAddr);

            // 3. 建立免配对 GATT 连接、订阅 Notify 并完成 AUTH 握手
            {
                BluetoothLEDevice bleDevice{ nullptr };
                GattSession gattSession{ nullptr };
                GattDeviceService gattService{ nullptr };
                GattCharacteristic commandChar{ nullptr };
                GattCharacteristic responseChar{ nullptr };
                winrt::event_token connToken{};
                bool hasConnToken = false;
                winrt::event_token notifyToken{};
                bool hasNotifyToken = false;
                auto bridge = std::make_shared<ConnectionNotifyBridge>();

                auto closeGattResources = [&]() noexcept {
                    if (hasNotifyToken && responseChar)
                    {
                        try { responseChar.ValueChanged(notifyToken); } catch (...) {}
                        hasNotifyToken = false;
                    }
                    if (gattService)
                    {
                        try { gattService.Close(); } catch (...) {}
                        gattService = nullptr;
                    }
                    if (gattSession)
                    {
                        try { gattSession.MaintainConnection(false); } catch (...) {}
                        try { gattSession.Close(); } catch (...) {}
                        gattSession = nullptr;
                    }
                    if (hasConnToken && bleDevice)
                    {
                        try { bleDevice.ConnectionStatusChanged(connToken); } catch (...) {}
                        hasConnToken = false;
                    }
                    if (bleDevice)
                    {
                        try { bleDevice.Close(); } catch (...) {}
                        bleDevice = nullptr;
                    }
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        auto it = claimedAddresses.find(connectAddr);
                        if (it != claimedAddresses.end() && it->second == session->monitorId)
                        {
                            claimedAddresses.erase(it);
                        }
                    }
                };

                EmitStatus(session, BleStatus::Connecting, std::nullopt);

                try
                {
                    auto devOpt = AwaitWithTimeout(
                        BluetoothLEDevice::FromBluetoothAddressAsync(connectAddr),
                        kConnectTimeout,
                        session->stopped);
                    if (devOpt && *devOpt)
                    {
                        bleDevice = *devOpt;
                    }
                    else if (!session->stopped.load())
                    {
                        failStage = "from_addr";
                    }

                    size_t maxChunkSize = 20;
                    uint16_t negotiatedMtu = 23;
                    if (bleDevice && !session->stopped.load())
                    {
                        std::weak_ptr<ConnectionNotifyBridge> weakBridge = bridge;
                        std::weak_ptr<Session> weakSession = session;
                        connToken = bleDevice.ConnectionStatusChanged([weakBridge, weakSession](
                            BluetoothLEDevice const& sender,
                            IInspectable const&) {
                            try
                            {
                                if (sender.ConnectionStatus() == BluetoothConnectionStatus::Disconnected)
                                {
                                    if (auto b = weakBridge.lock())
                                    {
                                        std::lock_guard<std::mutex> lock(b->mutex);
                                        b->disconnected = true;
                                        b->cv.notify_all();
                                    }
                                    if (auto s = weakSession.lock())
                                    {
                                        s->cv.notify_all();
                                    }
                                }
                            }
                            catch (...)
                            {
                            }
                        });
                        hasConnToken = true;

                        if (auto sessOpt = AwaitWithTimeout(
                                GattSession::FromDeviceIdAsync(bleDevice.BluetoothDeviceId()),
                                std::chrono::seconds(3),
                                session->stopped))
                        {
                            if (*sessOpt)
                            {
                                gattSession = *sessOpt;
                                try
                                {
                                    gattSession.MaintainConnection(true);
                                }
                                catch (...)
                                {
                                }
                                uint16_t pdu = gattSession.MaxPduSize();
                                if (pdu > 23)
                                {
                                    negotiatedMtu = pdu;
                                    maxChunkSize = static_cast<size_t>(pdu - 3);
                                }
                            }
                        }

                        auto svcOpt = AwaitWithTimeout(
                            bleDevice.GetGattServicesForUuidAsync(kServiceGuid, BluetoothCacheMode::Uncached),
                            kConnectTimeout,
                            session->stopped);
                        if (svcOpt && svcOpt->Status() == GattCommunicationStatus::Success && svcOpt->Services().Size() > 0)
                        {
                            gattService = svcOpt->Services().GetAt(0);
                        }
                        else if (!session->stopped.load())
                        {
                            failStage = "service";
                        }
                    }

                    if (gattService && !session->stopped.load())
                    {
                        auto cmdOpt = AwaitWithTimeout(
                            gattService.GetCharacteristicsForUuidAsync(kCommandGuid, BluetoothCacheMode::Uncached),
                            kCommandTimeout,
                            session->stopped);
                        auto rspOpt = AwaitWithTimeout(
                            gattService.GetCharacteristicsForUuidAsync(kResponseGuid, BluetoothCacheMode::Uncached),
                            kCommandTimeout,
                            session->stopped);

                        if (cmdOpt && cmdOpt->Status() == GattCommunicationStatus::Success && cmdOpt->Characteristics().Size() > 0 &&
                            rspOpt && rspOpt->Status() == GattCommunicationStatus::Success && rspOpt->Characteristics().Size() > 0)
                        {
                            auto candCmd = cmdOpt->Characteristics().GetAt(0);
                            auto candRsp = rspOpt->Characteristics().GetAt(0);
                            auto cmdProps = candCmd.CharacteristicProperties();
                            auto rspProps = candRsp.CharacteristicProperties();
                            bool canWrite = ((cmdProps & GattCharacteristicProperties::Write) == GattCharacteristicProperties::Write) ||
                                            ((cmdProps & GattCharacteristicProperties::WriteWithoutResponse) == GattCharacteristicProperties::WriteWithoutResponse);
                            bool canNotify = ((rspProps & GattCharacteristicProperties::Notify) == GattCharacteristicProperties::Notify);
                            if (canWrite && canNotify)
                            {
                                commandChar = candCmd;
                                responseChar = candRsp;
                            }
                        }
                        if ((!commandChar || !responseChar) && !session->stopped.load())
                        {
                            failStage = "chars";
                        }
                    }

                    bool cccdReady = false;
                    if (commandChar && responseChar && !session->stopped.load())
                    {
                        std::weak_ptr<ConnectionNotifyBridge> weakBridge = bridge;
                        std::weak_ptr<Session> weakSession = session;
                        notifyToken = responseChar.ValueChanged([weakBridge, weakSession](
                            GattCharacteristic const&,
                            GattValueChangedEventArgs const& args) {
                            auto b = weakBridge.lock();
                            if (!b) return;
                            std::vector<uint8_t> bytes;
                            try
                            {
                                bytes = BufferToBytes(args.CharacteristicValue());
                            }
                            catch (...)
                            {
                                return;
                            }
                            if (bytes.empty()) return;

                            bool woke = false;
                            {
                                std::lock_guard<std::mutex> lock(b->mutex);
                                auto appended = b->lineBuffer.Append(bytes.data(), bytes.size());
                                if (!appended.ok)
                                {
                                    b->protocolFailed = true;
                                    woke = true;
                                }
                                else
                                {
                                    for (auto const& line : appended.lines)
                                    {
                                        auto decoded = BleProtocol::Response::Decode(line);
                                        if (!decoded)
                                        {
                                            b->protocolFailed = true;
                                            woke = true;
                                            break;
                                        }
                                        b->responses.push_back(std::move(*decoded));
                                        woke = true;
                                    }
                                }
                                if (woke)
                                {
                                    b->cv.notify_all();
                                }
                            }
                            if (woke)
                            {
                                if (auto s = weakSession.lock())
                                {
                                    s->cv.notify_all();
                                }
                            }
                        });
                        hasNotifyToken = true;

                        auto cccdStatus = AwaitWithTimeout(
                            responseChar.WriteClientCharacteristicConfigurationDescriptorAsync(
                                GattClientCharacteristicConfigurationDescriptorValue::Notify),
                            kCommandTimeout,
                            session->stopped);
                        cccdReady = cccdStatus && *cccdStatus == GattCommunicationStatus::Success;
                        if (!cccdReady && !session->stopped.load())
                        {
                            failStage = "cccd";
                        }
                    }

                    if (cccdReady && !session->stopped.load())
                    {
                        EmitStatus(session, BleStatus::Authenticating, std::nullopt);
                        auto authRoundTrip = ExecuteRoundTrip(
                            session,
                            bridge,
                            commandChar,
                            BleProtocol::CommandName::Auth,
                            session->authPayload,
                            maxChunkSize);

                        if (!authRoundTrip)
                        {
                            if (!session->stopped.load())
                            {
                                failStage = "auth_timeout";
                            }
                        }
                        else
                        {
                            auto const& [authResp, authRtt] = *authRoundTrip;
                            if (!authResp.ok)
                            {
                                failStage = "auth_rejected";
                                if (authResp.err && *authResp.err == BleProtocol::kRateLimitedError)
                                {
                                    backoffErrorCode = std::string(BleProtocol::kRateLimitedError);
                                }
                                else
                                {
                                    suspendAuthFailed = true;
                                }
                            }
                            else if (!session->target.deviceId.empty() &&
                                     authResp.deviceId &&
                                     *authResp.deviceId != session->target.deviceId)
                            {
                                // 连接到了错误的同型号显示器，拉黑该地址立即重新扫描
                                failStage = "wrong_device_id";
                                rejectedAddresses.insert(connectAddr);
                                immediateRetry = true;
                            }
                            else
                            {
                                // 鉴权通过！重置退避并立即同步 STATE + 采样 PING RTT
                                reachedReady = true;
                                currentBackoffMs = BleProtocol::kInitialRetryBackoffMs;
                                std::optional<std::string> resolvedId = authResp.deviceId;
                                if (!resolvedId && !session->target.deviceId.empty())
                                {
                                    resolvedId = session->target.deviceId;
                                }
                                std::string formattedAddr = BleProtocol::FormatBluetoothAddress(connectAddr);
                                {
                                    std::lock_guard<std::mutex> lock(mutex);
                                    if (resolvedId) session->target.deviceId = *resolvedId;
                                    session->target.bleAddress = formattedAddr;
                                }
                                EmitIdentify(session->monitorId, resolvedId, formattedAddr);
                                {
                                    // 进入健康在线态：清掉连接过程中积压的唤醒 / 退避重置请求，避免随后误打断刚建立的 GATT 连接
                                    std::lock_guard<std::mutex> lock(session->mutex);
                                    session->wakeRequested = false;
                                    session->resetBackoffRequested.store(false);
                                    ++session->readyGeneration;
                                    session->authenticatedDeviceId = authResp.deviceId.value_or("");
                                    session->ready.store(true);
                                }
                                EmitStatus(session, BleStatus::Ready, authRtt);
                                MiDisplay::AppLogger::Shared().Info(
                                    "BLE connected: monitorId=" + session->monitorId +
                                    " deviceId=" + (resolvedId ? *resolvedId : std::string("<none>")) +
                                    " addr=" + formattedAddr +
                                    " mtu=" + std::to_string(negotiatedMtu) +
                                    " authRttMs=" + std::to_string(authRtt),
                                    MiDisplay::LogCategory::Ble);

                                // 立即同步一次完整状态（STATE\n）
                                if (auto stateSync = BleProtocol::Command::State().Encode())
                                {
                                    if (auto stateRt = ExecuteRoundTrip(
                                            session, bridge, commandChar,
                                            BleProtocol::CommandName::State, *stateSync, maxChunkSize))
                                    {
                                        if (stateRt->first.ok)
                                        {
                                            EmitState(session->monitorId, stateRt->first);
                                        }
                                    }
                                }

                                // 采样一次轻量 PING\n 真实控制 RTT
                                int latestRtt = authRtt;
                                if (auto pingCmd = BleProtocol::Command::Ping().Encode())
                                {
                                    if (auto pingRt = ExecuteRoundTrip(
                                            session, bridge, commandChar,
                                            BleProtocol::CommandName::Ping, *pingCmd, maxChunkSize))
                                    {
                                        if (pingRt->first.ok)
                                        {
                                            latestRtt = pingRt->second;
                                            EmitStatus(session, BleStatus::Ready, latestRtt);
                                        }
                                    }
                                }

                                auto nextPingAt = std::chrono::steady_clock::now() + kPeriodicPingInterval;
                                char const* readyExitReason = "stopped";

                                auto classifyBridgeOrFallback = [&](char const* fallbackReason) -> char const* {
                                    if (session->stopped.load()) return "stopped";
                                    std::lock_guard<std::mutex> lock(bridge->mutex);
                                    if (bridge->disconnected) return "disconnected";
                                    if (bridge->protocolFailed) return "protocol_failed";
                                    return fallbackReason;
                                };

                                // 4. Ready 命令与状态推送主循环
                                while (!session->stopped.load())
                                {
                                    // 先处理后台收到的主动 STATE 推送或断线标记
                                    std::vector<BleProtocol::Response> pushes;
                                    bool linkBroken = false;
                                    bool isDisconnected = false;
                                    {
                                        std::lock_guard<std::mutex> lock(bridge->mutex);
                                        if (bridge->disconnected || bridge->protocolFailed)
                                        {
                                            linkBroken = true;
                                            isDisconnected = bridge->disconnected;
                                        }
                                        else
                                        {
                                            while (!bridge->responses.empty())
                                            {
                                                auto r = std::move(bridge->responses.front());
                                                bridge->responses.pop_front();
                                                if (r.cmd == BleProtocol::CommandName::State && r.ok)
                                                {
                                                    pushes.push_back(std::move(r));
                                                }
                                            }
                                        }
                                    }
                                    for (auto const& push : pushes)
                                    {
                                        EmitState(session->monitorId, push);
                                    }
                                    if (linkBroken)
                                    {
                                        readyExitReason = isDisconnected ? "disconnected" : "protocol_failed";
                                        break;
                                    }

                                    std::optional<PendingCommand> nextCmd;
                                    {
                                        std::unique_lock<std::mutex> lock(session->mutex);
                                        if (session->queue.empty())
                                        {
                                            auto waitUntil = std::min(
                                                nextPingAt,
                                                std::chrono::steady_clock::now() + std::chrono::milliseconds(150));
                                            session->cv.wait_until(lock, waitUntil, [&session] {
                                                return session->stopped.load() || !session->queue.empty() || session->wakeRequested;
                                            });
                                        }
                                        if (session->stopped.load())
                                        {
                                            readyExitReason = "stopped";
                                            break;
                                        }
                                        if (session->wakeRequested)
                                        {
                                            session->wakeRequested = false;
                                            readyExitReason = "wake";
                                            break;
                                        }
                                        if (!session->queue.empty())
                                        {
                                            nextCmd = std::move(session->queue.front());
                                            session->queue.pop_front();
                                        }
                                    }

                                    if (nextCmd)
                                    {
                                        auto const& ticket = nextCmd->handoff;
                                        if (ticket)
                                        {
                                            // A STATE broadcast from another controller may
                                            // have arrived while this queue was asleep. Don't
                                            // consume it as the result of our new readback.
                                            std::deque<BleProtocol::Response> queued;
                                            {
                                                std::lock_guard lock(bridge->mutex);
                                                queued.swap(bridge->responses);
                                                linkBroken = bridge->disconnected || bridge->protocolFailed;
                                            }
                                            for (auto const& r : queued)
                                                if (r.cmd == BleProtocol::CommandName::State && r.ok)
                                                    EmitState(session->monitorId, r);
                                            if (linkBroken || !ticket->Begin())
                                            {
                                                ticket->Complete(std::nullopt);
                                                if (linkBroken) break;
                                                continue;
                                            }
                                        }
                                        auto rt = ExecuteRoundTrip(
                                            session,
                                            bridge,
                                            commandChar,
                                            nextCmd->command.name,
                                            nextCmd->encoded,
                                            maxChunkSize,
                                            ticket ? ticket->deadline : std::chrono::steady_clock::time_point::max());
                                        if (!rt)
                                        {
                                            if (nextCmd->completion)
                                            {
                                                nextCmd->completion(std::nullopt, std::nullopt);
                                            }
                                            readyExitReason = classifyBridgeOrFallback("cmd_timeout");
                                            break;
                                        }
                                        if (nextCmd->command.name == BleProtocol::CommandName::Ping && rt->first.ok)
                                        {
                                            EmitStatus(session, BleStatus::Ready, rt->second);
                                        }
                                        nextPingAt = std::chrono::steady_clock::now() + kPeriodicPingInterval;
                                        if (nextCmd->completion)
                                        {
                                            nextCmd->completion(rt->first, rt->second);
                                        }
                                    }
                                    else if (std::chrono::steady_clock::now() >= nextPingAt)
                                    {
                                        auto pingEncoded = BleProtocol::Command::Ping().Encode();
                                        if (!pingEncoded)
                                        {
                                            readyExitReason = "protocol_failed";
                                            break;
                                        }
                                        auto rt = ExecuteRoundTrip(
                                            session,
                                            bridge,
                                            commandChar,
                                            BleProtocol::CommandName::Ping,
                                            *pingEncoded,
                                            maxChunkSize);
                                        if (!rt || !rt->first.ok)
                                        {
                                            readyExitReason = classifyBridgeOrFallback("ping_timeout");
                                            break;
                                        }
                                        EmitStatus(session, BleStatus::Ready, rt->second);
                                        nextPingAt = std::chrono::steady_clock::now() + kPeriodicPingInterval;
                                    }
                                }

                                std::string const exitMsg =
                                    "BLE ready exited: monitorId=" + session->monitorId +
                                    " deviceId=" + (resolvedId ? *resolvedId : std::string("<none>")) +
                                    " reason=" + readyExitReason;
                                if (std::string_view(readyExitReason) == "stopped" ||
                                    std::string_view(readyExitReason) == "wake")
                                {
                                    MiDisplay::AppLogger::Shared().Info(exitMsg, MiDisplay::LogCategory::Ble);
                                }
                                else
                                {
                                    MiDisplay::AppLogger::Shared().Warn(exitMsg, MiDisplay::LogCategory::Ble);
                                }
                            }
                        }
                    }
                }
                catch (...)
                {
                    if (!reachedReady && !failStage && !session->stopped.load())
                    {
                        failStage = !bleDevice ? "from_addr"
                            : !gattService ? "service"
                            : (!commandChar || !responseChar) ? "chars"
                            : "cccd";
                    }
                }

                session->ready.store(false);
                closeGattResources();
            }

            FailPendingQueue(session);
            if (session->stopped.load())
            {
                break;
            }

            // 断线或建连失败后从扫描缓存与已知服务集合中剔除该地址，防止下次扫描命中死缓存；
            // 已知设备短 ID 时不再盲连可能已轮换的旧 preferredAddress，直接走新鲜广播扫描。
            {
                std::lock_guard<std::mutex> lock(mutex);
                discovered.erase(connectAddr);
                knownServiceAddresses.erase(connectAddr);
                if (!session->target.deviceId.empty())
                {
                    triedPreferredDirect = true;
                }
            }
            if (!reachedReady)
            {
                uint64_t const failNowMs = static_cast<uint64_t>(GetTickCount64());
                failedAddressDeprioritizeUntil[connectAddr] = failNowMs + BleProtocol::kFailedAddressDeprioritizeMs;
            }

            if (suspendAuthFailed)
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "BLE handshake failed: monitorId=" + session->monitorId +
                    " addr=" + formattedConnectAddr +
                    " stage=" + (failStage ? failStage : "auth_rejected") +
                    " backoffMs=0",
                    MiDisplay::LogCategory::Ble);
                EmitStatus(session, BleStatus::AuthFailed, std::nullopt);
                std::unique_lock<std::mutex> lock(session->mutex);
                session->cv.wait(lock, [&session] {
                    return session->stopped.load() || session->wakeRequested;
                });
                session->wakeRequested = false;
                currentBackoffMs = BleProtocol::kInitialRetryBackoffMs;
                continue;
            }

            if (immediateRetry)
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "BLE handshake failed: monitorId=" + session->monitorId +
                    " addr=" + formattedConnectAddr +
                    " stage=" + (failStage ? failStage : "wrong_device_id") +
                    " backoffMs=0",
                    MiDisplay::LogCategory::Ble);
                continue;
            }

            auto backoff = BleProtocol::ComputeRetryBackoffMs(
                currentBackoffMs,
                backoffErrorCode ? std::optional<std::string_view>(*backoffErrorCode) : std::nullopt);
            currentBackoffMs = backoff.nextBackoffMs;
            if (!reachedReady)
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "BLE handshake failed: monitorId=" + session->monitorId +
                    " addr=" + formattedConnectAddr +
                    " stage=" + (failStage ? failStage : "from_addr") +
                    " backoffMs=" + std::to_string(backoff.waitMs),
                    MiDisplay::LogCategory::Ble);
            }
            EmitStatus(session, BleStatus::Retrying, std::nullopt);
            if (!InterruptibleSleep(session, std::chrono::milliseconds(backoff.waitMs)))
            {
                break;
            }
        }
    }
};

BleManager::BleManager() : m_impl(std::make_shared<Impl>())
{
}

BleManager::~BleManager()
{
    StopAll();
}

void BleManager::SetTarget(BleTarget const& target)
{
    m_impl->onStatus = OnStatus;
    m_impl->onIdentify = OnIdentify;
    m_impl->onState = OnState;
    m_impl->onDiscoveryUpdate = OnDiscoveryUpdate;
    m_impl->onCentralStateChange = OnCentralStateChange;

    RemoveTarget(target.monitorId);

    BleTarget normalized = target;
    normalized.deviceId = BleProtocol::NormalizeDeviceId(target.deviceId).value_or("");
    normalized.bleAddress = BleProtocol::NormalizeBluetoothAddress(target.bleAddress);

    auto session = std::make_shared<Impl::Session>();
    session->monitorId = normalized.monitorId;
    session->target = normalized;
    if (auto auth = BleProtocol::Command::Auth(normalized.token).Encode())
    {
        session->authPayload = std::move(*auth);
    }

    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        m_impl->sessions[normalized.monitorId] = session;
    }

    auto impl = m_impl;
    session->worker = std::thread([impl, session] {
        impl->RunSessionLoop(session);
    });
}

void BleManager::RemoveTarget(std::string const& monitorId)
{
    std::shared_ptr<Impl::Session> removed;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        auto it = m_impl->sessions.find(monitorId);
        if (it != m_impl->sessions.end())
        {
            removed = std::move(it->second);
            m_impl->sessions.erase(it);
        }
    }
    if (!removed)
    {
        return;
    }

    removed->stopped.store(true);
    {
        std::lock_guard<std::mutex> lock(removed->mutex);
        removed->wakeRequested = true;
    }
    removed->cv.notify_all();
    m_impl->scanCv.notify_all();

    if (removed->worker.joinable())
    {
        removed->worker.join();
    }
    Impl::FailPendingQueue(removed);
    m_impl->EmitStatus(removed, BleStatus::Stopped, std::nullopt);
}

void BleManager::Reconnect(std::string const& monitorId, bool force)
{
    std::shared_ptr<Impl::Session> session;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        auto it = m_impl->sessions.find(monitorId);
        if (it != m_impl->sessions.end())
        {
            session = it->second;
        }
    }
    if (!session)
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(session->mutex);
        // 已处于 Ready 健康在线态：不要无故打断关闭现有 GATT 连接（除非显式强制重置）
        if ((session->ready.load() || session->status == BleStatus::Ready) && !force)
        {
            return;
        }
        session->resetBackoffRequested.store(true);
        session->wakeRequested = true;
    }
    session->cv.notify_all();
    m_impl->scanCv.notify_all();
}

void BleManager::ReconnectAll()
{
    std::vector<std::shared_ptr<Impl::Session>> pending;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        for (auto const& kv : m_impl->sessions)
        {
            if (kv.second && !kv.second->ready.load())
            {
                pending.push_back(kv.second);
            }
        }
    }
    for (auto const& session : pending)
    {
        {
            std::lock_guard<std::mutex> lock(session->mutex);
            // 鉴权失败（Token 错误）的会话不随唤醒重试，避免触发显示器端 rate_limited 锁定
            if (session->status == BleStatus::AuthFailed || session->status == BleStatus::InvalidToken)
            {
                continue;
            }
            session->resetBackoffRequested.store(true);
            session->wakeRequested = true;
        }
        session->cv.notify_all();
    }
    m_impl->scanCv.notify_all();
}

void BleManager::StopAll()
{
    std::vector<std::shared_ptr<Impl::Session>> active;
    Impl::DetachedWatcher detachedWatcher;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        m_impl->userDiscovering = false;
        for (auto& kv : m_impl->sessions)
        {
            if (kv.second)
            {
                kv.second->stopped.store(true);
                active.push_back(std::move(kv.second));
            }
        }
        m_impl->sessions.clear();
        detachedWatcher = m_impl->DetachWatcherLocked();
    }

    // 锁外停止并注销广播监听器，彻底消除与 WinRT MTA 回调的互锁
    detachedWatcher.Cleanup();

    m_impl->scanCv.notify_all();
    for (auto& session : active)
    {
        {
            std::lock_guard<std::mutex> lock(session->mutex);
            session->wakeRequested = true;
        }
        session->cv.notify_all();
    }
    for (auto& session : active)
    {
        if (session->worker.joinable())
        {
            session->worker.join();
        }
        Impl::FailPendingQueue(session);
    }
}

void BleManager::Send(
    std::string const& monitorId,
    BleProtocol::Command const& command,
    std::function<void(std::optional<BleProtocol::Response>, std::optional<int>)> completion)
{
    if (command.name == BleProtocol::CommandName::Auth)
    {
        if (completion) completion(std::nullopt, std::nullopt);
        return;
    }
    auto encoded = command.Encode();
    if (!encoded)
    {
        if (completion) completion(std::nullopt, std::nullopt);
        return;
    }

    std::shared_ptr<Impl::Session> session;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        auto it = m_impl->sessions.find(monitorId);
        if (it != m_impl->sessions.end())
        {
            session = it->second;
        }
    }
    if (!session)
    {
        if (completion) completion(std::nullopt, std::nullopt);
        return;
    }

    bool enqueued = false;
    {
        std::lock_guard<std::mutex> lock(session->mutex);
        if (session->status == BleStatus::Ready && !session->stopped.load())
        {
            session->queue.push_back(Impl::PendingCommand{
                command,
                std::move(*encoded),
                std::move(completion)
            });
            enqueued = true;
        }
    }
    if (!enqueued)
    {
        if (completion) completion(std::nullopt, std::nullopt);
        return;
    }
    session->cv.notify_all();
}

BleProtocol::HandoffTransport BleManager::BindHandoff(
    std::string const& monitorId, std::string const& expectedDeviceId) const
{
    auto const id = BleProtocol::NormalizeDeviceId(expectedDeviceId);
    if (!id) return {};
    std::shared_ptr<Impl::Session> bound;
    {
        std::lock_guard lock(m_impl->mutex);
        auto const it = m_impl->sessions.find(monitorId);
        if (it == m_impl->sessions.end()) return {};
        bound = it->second;
    }
    uint64_t generation;
    {
        std::lock_guard lock(bound->mutex);
        if (!bound->ready.load() || bound->stopped.load() || bound->authenticatedDeviceId != *id)
            return {};
        generation = bound->readyGeneration;
    }
    return [weak = std::weak_ptr<Impl::Session>(bound), generation](
        BleProtocol::Command const& command, BleProtocol::HandoffClock::time_point until)
        -> BleProtocol::HandoffReply {
        using Kind = BleProtocol::CommandName;
        if (command.name != Kind::State && command.name != Kind::Source && command.name != Kind::HpdHold
            && command.name != Kind::HpdRelease && command.name != Kind::HpdPulse) return {};
        auto encoded = command.Encode();
        auto session = weak.lock();
        if (!encoded || !session || BleProtocol::HandoffClock::now() >= until) return {};
        auto ticket = std::make_shared<BleProtocol::HandoffTicket>(until);
        {
            std::lock_guard lock(session->mutex);
            if (!session->ready.load() || session->stopped.load() || session->readyGeneration != generation)
                return {};
            // Stay behind any in-flight normal adjustment. A pre-existing
            // SOURCE must never run after a handoff has read the old input.
            session->queue.push_back(Impl::PendingCommand{
                command, std::move(*encoded),
                [ticket](std::optional<BleProtocol::Response> reply, std::optional<int>) {
                    ticket->Complete(std::move(reply));
                }, ticket
            });
        }
        session->cv.notify_one();
        return ticket->Wait();
    };
}

void BleManager::Ping(
    std::string const& monitorId,
    std::function<void(std::optional<int>)> completion)
{
    Send(monitorId, BleProtocol::Command::Ping(), [completion](
        std::optional<BleProtocol::Response> const& resp,
        std::optional<int> rtt) {
        if (!completion) return;
        if (resp && resp->ok && rtt)
        {
            completion(rtt);
        }
        else
        {
            completion(std::nullopt);
        }
    });
}

void BleManager::StartDiscovery()
{
    m_impl->onDiscoveryUpdate = OnDiscoveryUpdate;
    m_impl->onCentralStateChange = OnCentralStateChange;

    std::atomic<bool> neverCancel{ false };
    BleStatus adapterStatus = ProbeAdapterStatus(neverCancel);
    if (OnCentralStateChange)
    {
        OnCentralStateChange(adapterStatus);
    }

    std::function<void(std::vector<BleProtocol::DiscoveredBleDevice> const&)> cb;
    Impl::DetachedWatcher staleWatcher;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        m_impl->userDiscovering = true;
        m_impl->discovered.clear();
        cb = m_impl->onDiscoveryUpdate;
        if (adapterStatus == BleStatus::Scanning)
        {
            staleWatcher = m_impl->ReconcileWatcherLocked();
        }
    }
    staleWatcher.Cleanup();
    if (cb)
    {
        cb({});
    }
}

void BleManager::StopDiscovery()
{
    Impl::DetachedWatcher detached;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        m_impl->userDiscovering = false;
        detached = m_impl->ReconcileWatcherLocked();
    }
    detached.Cleanup();
}

// MARK: - 通过 ADB 一键配对蓝牙

std::optional<std::wstring> BleProvisioner::BundledApkPath()
{
    auto found = Util::FindAsset(L"MiDisplayBLE.apk");
    if (found.empty())
    {
        found = Util::FindAsset(L"MonitorSwitchBLE.apk");
    }
    if (found.empty())
    {
        return std::nullopt;
    }
    return found;
}

std::string BleProvisioner::RandomDigitsToken()
{
    std::random_device rd;
    std::string out;
    out.reserve(8);
    for (int i = 0; i < 8; ++i)
    {
        out.push_back(static_cast<char>('0' + (rd() % 10)));
    }
    return out;
}

BleProvisioner::ProvisionOutcome BleProvisioner::ProvisionViaAdb(
    std::wstring const& rawAdbAddress,
    std::string const& existingToken,
    std::function<void(std::wstring const&)> progress)
{
    ProvisionOutcome outcome;

    auto serialOpt = Config::Normalize(rawAdbAddress);
    if (!serialOpt)
    {
        outcome.errorMessage = L"ADB 地址无效，请先填写显示器的局域网 IPv4 地址。";
        return outcome;
    }
    if (!Adb::Binary())
    {
        outcome.errorMessage = L"未找到 adb，请先安装 Android platform-tools。";
        return outcome;
    }

    auto const& serial = *serialOpt;
    if (progress) progress(L"正在通过 ADB 连接显示器…");
    auto probe = Adb::Probe(serial);
    if (!probe.online)
    {
        outcome.errorMessage = probe.errorDetail.empty() ? L"无法通过 ADB 连接显示器。" : probe.errorDetail;
        return outcome;
    }

    // 1. 若本地（exe 同目录或 Assets\）存在 MiDisplayBLE.apk / MonitorSwitchBLE.apk 则自动安装/覆盖升级；
    //    否则检查显示器上是否已安装 com.monitorswitch.ble（支持直接写入 Token 广播完成一键配对）。
    if (auto apkPath = BundledApkPath())
    {
        if (progress) progress(L"正在安装显示器端蓝牙服务 APK…");
        auto install = Adb::Exec(serial, { L"install", L"-r", L"-d", *apkPath }, 120000);
        if (!install)
        {
            outcome.errorMessage = L"调用 adb 安装 APK 失败。";
            return outcome;
        }
        std::string combined = Util::WideToUtf8(install->output + L"\n" + install->errorOutput);
        if (install->exitCode != 0 || combined.find("Success") == std::string::npos)
        {
            auto classified = BleProtocol::Provisioner::ClassifyInstallFailure(combined);
            if (classified.signatureMismatch)
            {
                outcome.errorMessage = L"显示器上已装有不同签名的 MiDisplay BLE，请先在显示器上卸载它再重试。";
            }
            else
            {
                outcome.errorMessage = L"安装显示器端 APK 失败：" + Util::Utf8ToWide(classified.detail);
            }
            return outcome;
        }
        // 覆盖安装会终止旧进程：通过已导出的 BootReceiver 广播唤醒 BleControlService 前台服务
        Adb::Shell(
            serial,
            L"am broadcast --include-stopped-packages "
            L"-n com.monitorswitch.ble/.BootReceiver "
            L"-a com.monitorswitch.ble.ACTION_KEEP_ALIVE",
            5000);
    }
    else
    {
        auto pkgPath = Adb::Shell(serial, L"pm path com.monitorswitch.ble", 5000);
        if (!pkgPath || pkgPath->find(L"package:") == std::wstring::npos)
        {
            outcome.errorMessage = L"未找到 MiDisplayBLE.apk（可放入程序目录或 Assets\\），且显示器尚未安装 MiDisplay BLE 服务。";
            return outcome;
        }
    }

    // 2. 授予蓝牙权限并开启无障碍保活
    if (progress) progress(L"正在授予蓝牙权限并配置后台保活…");
    Adb::Shell(
        serial,
        L"pm grant com.monitorswitch.ble android.permission.BLUETOOTH_ADVERTISE; "
        L"pm grant com.monitorswitch.ble android.permission.BLUETOOTH_CONNECT; "
        L"pm grant com.monitorswitch.ble android.permission.BLUETOOTH_SCAN; "
        L"pm grant com.monitorswitch.ble android.permission.POST_NOTIFICATIONS; "
        L"pm grant com.monitorswitch.ble android.permission.WRITE_SECURE_SETTINGS",
        15000);
    Adb::Shell(serial, L"cmd deviceidle whitelist +com.monitorswitch.ble", 5000);

    if (auto currentAcc = Adb::Shell(serial, L"settings get secure enabled_accessibility_services", 5000))
    {
        if (auto merged = BleProtocol::Provisioner::MergedAccessibilityServices(Util::WideToUtf8(*currentAcc)))
        {
            Adb::Shell(
                serial,
                L"settings put secure enabled_accessibility_services '" + Util::Utf8ToWide(*merged) + L"'",
                5000);
        }
    }
    Adb::Shell(serial, L"settings put secure accessibility_enabled 1", 5000);

    // 顺带预置三个硬件直写 JAR，确保蓝牙配置完成即 100% 就位（缺失资源时静默跳过，不阻断配对）
    Mtk::DeployJar(serial);
    VolDirect::DeployJar(serial);
    Mtk::DeployHpdJar(serial);

    // 3. 生成或复用合法配对 Token，通过广播写入并读取 8 位设备短 ID
    if (progress) progress(L"正在写入配对 Token 并读取设备短 ID…");
    std::string token = BleProtocol::Provisioner::TokenToProvision(
        existingToken.empty() ? std::nullopt : std::optional<std::string_view>(existingToken),
        RandomDigitsToken());
    std::wstring hexToken = Util::Utf8ToWide(BleProtocol::Provisioner::HexEncode(token));

    auto broadcastOut = Adb::Shell(
        serial,
        L"am broadcast --include-stopped-packages "
        L"-n 'com.monitorswitch.ble/.MainActivity$TokenReceiver' "
        L"-a com.monitorswitch.ble.ACTION_SET_TOKEN --es token_hex " + hexToken +
        L" --ez preserve_existing true",
        10000);
    auto parsed = BleProtocol::Provisioner::ParseBroadcastOutput(
        broadcastOut ? Util::WideToUtf8(*broadcastOut) : "");
    if (!parsed.accepted)
    {
        outcome.errorMessage = L"显示器端未接受配对 Token，请在显示器上打开一次 MiDisplay BLE 后重试。";
        return outcome;
    }

    // 4. 确认 BleControlService 前台服务已启动
    if (progress) progress(L"正在确认显示器蓝牙服务运行状态…");
    auto waitService = [&serial](int attempts) -> bool {
        for (int i = 0; i < attempts; ++i)
        {
            if (i > 0) std::this_thread::sleep_for(std::chrono::seconds(1));
            auto svcs = Adb::Shell(serial, L"dumpsys activity services com.monitorswitch.ble", 8000);
            if (svcs && svcs->find(L"BleControlService") != std::wstring::npos)
            {
                return true;
            }
        }
        return false;
    };

    bool running = waitService(4);
    if (!running)
    {
        auto srcRaw = Adb::Shell(serial, L"settings get global mitv.tvplayer.hdmi.last.source", 3000);
        auto srcBefore = srcRaw ? Util::ParseInt(*srcRaw) : std::nullopt;
        Adb::Shell(serial, L"am start -W -n com.monitorswitch.ble/.MainActivity", 15000);
        running = waitService(6);
        if (srcBefore && BleProtocol::IsValidSourceId(*srcBefore))
        {
            Adb::Shell(
                serial,
                L"am start -a com.xiaomi.mitv.tvplayer.EXTSRC_PLAY "
                L"-n com.xiaomi.mitv.tvplayer/.ExternalSourceActivity "
                L"--ei input " + std::to_wstring(*srcBefore) + L" -f 0x10000000",
                5000);
        }
    }

    if (!running)
    {
        outcome.errorMessage = L"显示器端蓝牙服务未能自动拉起，请在显示器上打开一次 MiDisplay BLE 并授予蓝牙权限。";
        return outcome;
    }

    outcome.ok = true;
    // 新版 APK 返回 data="<deviceId>:<effectiveToken>"：复用显示器已有的随机 Token，
    // 绝不覆盖同一局域网已配对的 Mac，避免把对方踢下线；旧版仅返回 deviceId，沿用本地生成/已有 Token
    outcome.token = parsed.effectiveToken ? *parsed.effectiveToken : std::move(token);
    outcome.deviceId = parsed.deviceId.value_or("");
    return outcome;
}
