#pragma once

// MiDisplay Peer Synergy v2 网络引擎（Winsock2 + LanScanner，无配对码、无会话加密）：
// - UDP 49527 周期发现广播 ("MDP1", v=2, 2s) + "discover" 立即单播回包 + "ping"/"pong" RTT 滞回选路
// - 主动 /24 子网 TCP 49528 并发探测扫描（32 并发非阻塞 select，250ms 超时，"MDH2" probe_hello <-> probe_ack 双向发现）
// - 零配对码一键直连（"MDH2" client_hello <-> server_hello），支持双向同时拨号自动互信与首次来连 30s 弹窗确认
// - 握手后 12B 大端明文二进制帧收发（无密文、无 GCM Tag），100% 兼容 Wave 3 剪贴板/大文件与 Wave 4 Soft KVM
// - 握手 + 心跳双向时间戳校准 CanonicalClock，保障跨机 LWW 布局同步不受系统时钟偏差影响

#include "ClipboardSyncProtocol.h"
#include "PeerLayout.h"
#include "PeerProtocol.h"
#include "DisplayHandoff.h"
#include "RustSynergyBridge.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace PeerLink
{
    enum class ConnectionState : int
    {
        Unpaired = 0,
        Disconnected = 1,
        Connecting = 2,
        Connected = 3,
    };

    // 连接介质（本机出站 socket 所在网卡）
    enum class TransportKind : uint8_t
    {
        Unknown = 0,
        Wired = 1,
        Wifi = 2,
    };

    // 控制信道 RTT 滑窗统计器（16 样本，>= 25ms 尖峰计数；与 macOS PeerRttTracker 100% 对称）
    class ControlRttTracker
    {
    public:
        static constexpr size_t kDefaultCapacity = 16;
        static constexpr int64_t kDefaultSpikeThresholdMs = 25;
        static constexpr int64_t kMaxClampedRttMs = 5000;

        explicit ControlRttTracker(
            size_t capacity = kDefaultCapacity,
            int64_t spikeThresholdMs = kDefaultSpikeThresholdMs) noexcept
            : m_capacity(capacity > 0 ? capacity : 1)
            , m_spikeThresholdMs(spikeThresholdMs > 0 ? spikeThresholdMs : 1)
        {
        }

        void Record(int64_t rttMs)
        {
            int64_t const clamped = std::clamp<int64_t>(rttMs, 0, kMaxClampedRttMs);
            m_samplesMs.push_back(clamped);
            if (m_samplesMs.size() > m_capacity)
            {
                m_samplesMs.erase(
                    m_samplesMs.begin(),
                    m_samplesMs.begin() + static_cast<std::ptrdiff_t>(m_samplesMs.size() - m_capacity));
            }
        }

        void Reset() noexcept
        {
            m_samplesMs.clear();
        }

        size_t SampleCount() const noexcept { return m_samplesMs.size(); }
        int64_t LatestMs() const noexcept { return m_samplesMs.empty() ? 0 : m_samplesMs.back(); }

        int64_t MedianMs() const
        {
            if (m_samplesMs.empty()) return 0;
            std::vector<int64_t> sorted = m_samplesMs;
            std::sort(sorted.begin(), sorted.end());
            return sorted[sorted.size() / 2];
        }

        int64_t MaxMs() const noexcept
        {
            int64_t peak = 0;
            for (int64_t v : m_samplesMs)
            {
                if (v > peak) peak = v;
            }
            return peak;
        }

        size_t SpikeCount() const noexcept
        {
            size_t spikes = 0;
            for (int64_t v : m_samplesMs)
            {
                if (v >= m_spikeThresholdMs) ++spikes;
            }
            return spikes;
        }

    private:
        size_t m_capacity{ kDefaultCapacity };
        int64_t m_spikeThresholdMs{ kDefaultSpikeThresholdMs };
        std::vector<int64_t> m_samplesMs;
    };

    struct DiscoveredHost
    {
        std::string hostId;
        std::string hostName;
        std::string os;
        std::string bestIp;
        uint16_t ctrlPort{ PeerProtocol::kTcpControlPort };
        uint16_t bulkPort{ PeerProtocol::kTcpBulkPort };
        bool isLinkLocal{ false };
        bool isWiredHint{ false };
        int rttMs{ -1 };
        uint64_t lastSeenMs{ 0 };
    };

    struct PendingTrustRequest
    {
        std::string hostId;
        std::string hostName;
        std::string os;
        std::string ip;

        bool operator==(PendingTrustRequest const&) const = default;
    };

    struct StateSnapshot
    {
        ConnectionState state{ ConnectionState::Unpaired };
        bool paired{ false };
        bool controlConnected{ false };
        bool bulkConnected{ false };
        // 单调递增的 Control TCP 会话代际（静默换链时即使 controlConnected 始终为 true 也会递增，用于触发音频 0x40 重握手）
        uint64_t controlSessionGeneration{ 0 };
        uint64_t bulkSessionGeneration{ 0 };
        bool activeIsLinkLocal{ false };
        bool activeIsWired{ false };
        bool isScanning{ false };
        int activeRttMs{ -1 };
        std::string activePeerIp;
        uint32_t activePeerScopeId{ 0 };
        // 控制通道 socket 的真实本机出站 IP 与网卡介质（getsockname + GetAdaptersAddresses）
        std::string activeLocalIp;
        TransportKind activeLocalTransport{ TransportKind::Unknown };
        // 对端上报的连接介质与 Link-Local 标记，以及 16 样本控制信道 RTT 抖动统计
        TransportKind peerTransport{ TransportKind::Unknown };
        bool isLinkLocal{ false };
        size_t rttSampleCount{ 0 };
        int64_t rttLatestMs{ 0 };
        int64_t rttMedianMs{ 0 };
        int64_t rttMaxMs{ 0 };
        size_t rttSpikeCount{ 0 };
        bool peerSupportsSymmetricV2{ false };
        bool clockSynchronized{ false };
        int64_t clockMinRttUs{ 4000 };
        int64_t clockEpsilonUs{ 2000 };
        int64_t clockPeerMinusLocalOffsetUs{ 0 };
        std::string localHostId;
        std::string localHostName;
        std::string peerHostId;
        std::string peerHostName;
        std::string peerOs;
        std::optional<PendingTrustRequest> pendingTrust;
        std::string lastError;
        std::vector<DiscoveredHost> discoveredHosts;
    };

    struct Callbacks
    {
        // The generation belongs to the socket that supplied the frame.
        // Keep it with queued work even if a new channel is already active.
        using MessageHandler = std::function<void(PeerProtocol::PeerMessageType, uint16_t /*streamId*/,
                                                   std::vector<uint8_t> const&, uint64_t /*sourceGeneration*/)>;
        std::function<void(StateSnapshot const&)> onStateChanged;
        MessageHandler onControlMessage;
        MessageHandler onBulkMessage;
        std::function<void(PeerProtocol::TrustedPeerRecord const&)> onPairingSucceeded;
        std::function<void(std::string const& /*error*/)> onPairingFailed;
        std::function<void()> onRemoteUnpaired;
        // OS 单播地址变化（网线插拔 / DHCP / APIPA / fe80:: 就绪）经 ~500ms 防抖后回调；
        // 调用线程为 PeerLink 监督线程，回调内请勿长时间阻塞（UI 侧应 dispatch）。
        std::function<void()> onLocalNetworkChanged;
    };

    class Manager
    {
    public:
        Manager();
        ~Manager();

        Manager(Manager const&) = delete;
        Manager& operator=(Manager const&) = delete;

        bool Start(
            PeerProtocol::PeerLinkConfig const& config,
            std::string localHostName,
            Callbacks callbacks);

        void Stop();

        void UpdateConfig(PeerProtocol::PeerLinkConfig const& config);

        // 触发主动发现：UDP "discover" 广播（含 169.254.255.255）+ /24 子网 32 并发 TCP 49528 probe_hello
        void ScanNow();

        // 零配对码一键直连（按发现列表 hostId 或手动 IP）
        bool ConnectToHost(std::string const& targetHostId);
        bool ConnectToIp(std::string const& ip, uint16_t ctrlPort = PeerProtocol::kTcpControlPort);

        // 响应首次来连信任确认（allow = true 允许并持久化互信；false 拒绝并关闭）
        void ApprovePendingTrust(bool allow);

        // 发送 0x03 PeerUnpairNotify 并解除配对、断开当前 Control / Bulk 通道
        void Unpair();

        // 返回经握手/心跳校准后的权威网络时间戳（单调递增 >= currentLayoutUpdatedAtMs + 1）
        int64_t CanonicalNowMs(int64_t currentLayoutUpdatedAtMs = 0) const;

        // 明文 12B 帧头发送 Control / Bulk 帧（线程安全，签名与 Wave 3/4 100% 保持一致）
        bool SendControlMessage(
            PeerProtocol::PeerMessageType msgType,
            uint8_t const* payload,
            size_t payloadLen,
            uint16_t streamId = 0);

        bool SendControlJson(
            PeerProtocol::PeerMessageType msgType,
            std::string_view jsonPayload,
            uint16_t streamId = 0);

        bool SendTopologyHello(std::string_view jsonPayload, uint64_t generation, std::string_view peerId);
        bool SendDisplayHandoff(std::string_view jsonPayload, uint64_t generation, std::string_view peerId);
        bool SendDisplayIdentify(std::string_view jsonPayload, uint64_t generation, std::string_view peerId);

        bool SendBulkMessage(
            PeerProtocol::PeerMessageType msgType,
            uint8_t const* payload,
            size_t payloadLen,
            uint16_t streamId = 0);

        // Priority + DRR Bulk 帧调度接口（供多流并发文件传输、暂停/继续即时让渡带宽与 64KB/256KB 动态切片使用）
        bool EnqueueBulkFrame(
            PeerProtocol::PeerMessageType msgType,
            uint8_t const* payload,
            size_t payloadLen,
            uint16_t streamId,
            ClipboardSync::BulkPriority priority = ClipboardSync::BulkPriority::Auto);

        std::vector<ClipboardSync::BulkFrame> PurgeBulkStream(
            uint16_t streamId,
            bool rejectFutureUntilUnblocked = false);

        void UnblockBulkStream(uint16_t streamId);
        void RemoveBulkStream(uint16_t streamId);
        void SetBulkStreamMetadata(uint16_t streamId, bool manifestFinal, uint64_t totalBytes);
        bool ShouldUseSmallBulkChunks() const;

        // 记录对端带内通告的物理网卡端点（TopologyHello.advertisedEndpoints）。
        // 端点集合发生变化时立即清零有线升轨退避，下一监督周期即尝试 Windows -> 对端 有线主动出站升轨。
        void SetPeerAdvertisedEndpoints(
            std::string const& hostId,
            std::vector<PeerProtocol::PeerAdvertisedEndpoint> const& endpoints);

        // 记录对端通过 TopologyHello 上报的连接介质（供 StateSnapshot 暴露给 SoftKvmEngine 自适应回报率控制器）
        void SetPeerTransport(TransportKind transport);

        PeerProtocol::PeerClockSync ClockSyncSnapshot() const;
        bool PeerSupportsSymmetricV2() const noexcept;
        void TriggerClockSyncWarmupBurst(int count = 8);
        void SetClockSyncHighRate(bool pooledActive) noexcept;

        StateSnapshot GetStateSnapshot() const;
        // Zero matches only a disconnected channel.
        bool IsCurrentSession(bool isBulk, uint64_t generation) const;

        // Phase 3 Rust core-rs 协同桥接挂载点（非拥有指针；调用方须在销毁 Bridge 前先传入 nullptr 解绑）
        void AttachSynergyBridge(MiDisplay::Synergy::RustSynergyBridge* bridge) noexcept;

    private:
        bool SendSessionJson(PeerProtocol::PeerMessageType type, std::string_view jsonPayload,
            uint64_t generation, std::string_view peerId);
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
} // namespace PeerLink
