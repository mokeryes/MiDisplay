#pragma once

// MiDisplay Peer Link 网络引擎（Winsock2 + LanScanner + PeerCrypto）：
// - UDP 49527 周期发现广播 ("MDP1", 2s, 覆盖 RFC 1918 + 169.254.0.0/16 网线直连) 与单播 RTT 探测
// - 基于 PeerLayout::EndpointSelector 的 RTT 滞回选路与断线瞬间故障切换
// - 双通道 TCP（Control 49528 TCP_NODELAY + Bulk 49529 256KB 缓冲）
// - 完整 "MDH1" pair / resume P-256 ECDH + ECDSA 双向认证握手与 AES-256-GCM 加密二进制帧收发
// - 干净回调钩子，支持 Phase 2 (拓扑/布局/双向 DDC 中继)、Phase 3 (剪贴板/大文件) 与 Phase 4 (Soft KVM)

#include "PeerCrypto.h"
#include "PeerLayout.h"
#include "PeerProtocol.h"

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
        bool pairingOpen{ false };
        std::string idFingerprint;
        int rttMs{ -1 };
        uint64_t lastSeenMs{ 0 };
    };

    struct StateSnapshot
    {
        ConnectionState state{ ConnectionState::Unpaired };
        bool paired{ false };
        bool controlConnected{ false };
        bool bulkConnected{ false };
        bool activeIsLinkLocal{ false };
        bool activeIsWired{ false };
        int activeRttMs{ -1 };
        std::string activePeerIp;
        std::string localHostId;
        std::string localHostName;
        std::string localFingerprint;
        std::string peerHostId;
        std::string peerHostName;
        std::string peerOs;
        bool pairingCodeActive{ false };
        std::string pairingCode;
        std::string lastError;
        std::vector<DiscoveredHost> discoveredHosts;
    };

    struct Callbacks
    {
        std::function<void(StateSnapshot const&)> onStateChanged;
        std::function<void(PeerProtocol::PeerMessageType, uint16_t /*streamId*/, std::vector<uint8_t> const&)> onControlMessage;
        std::function<void(PeerProtocol::PeerMessageType, uint16_t /*streamId*/, std::vector<uint8_t> const&)> onBulkMessage;
        std::function<void(PeerProtocol::TrustedPeerRecord const&)> onPairingSucceeded;
        std::function<void(std::string const& /*error*/)> onPairingFailed;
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

        // 生成 6 位一次性配对码并开启 120s 配对窗口（返回 6 位码）
        std::string OpenPairingCode();
        void ClosePairingCode();

        // 主动向发现列表中的对端发起 6 位配对码握手（Client 角色）
        bool PairWithHost(std::string const& targetHostId, std::string const& sixDigitCode);
        bool PairWithEndpoint(std::string const& ip, uint16_t ctrlPort, std::string const& sixDigitCode);

        // 解除配对并断开当前 Control / Bulk 通道
        void Unpair();

        // 加密发送 Control / Bulk 帧（线程安全）
        bool SendControlMessage(
            PeerProtocol::PeerMessageType msgType,
            uint8_t const* payload,
            size_t payloadLen,
            uint16_t streamId = 0);

        bool SendControlJson(
            PeerProtocol::PeerMessageType msgType,
            std::string_view jsonPayload,
            uint16_t streamId = 0);

        bool SendBulkMessage(
            PeerProtocol::PeerMessageType msgType,
            uint8_t const* payload,
            size_t payloadLen,
            uint16_t streamId = 0);

        StateSnapshot GetStateSnapshot() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
} // namespace PeerLink
