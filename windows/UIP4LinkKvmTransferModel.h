#pragma once

// Pure C++20 header-only P4b M3/M4/M5 models, deterministic state machines, and validators
// for MiDisplay (Windows & cross-platform test host).
// ZERO <windows.h>, ZERO WinRT/XAML, ZERO wcscpy_s.
// Mirrors macOS UIP4LinkKvmTransferModel.swift 1:1 and compiles cleanly under:
//   - Clang: clang++ -std=c++20 -Wall -Wextra -Werror -I windows
//   - MSVC:  /std:c++20 /EHsc /permissive- /utf-8 /W4

#include "UITransition.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace UIP4LinkKvmTransfer
{
    // =========================================================================
    // 0. Platform Capability Markers & Shared Constants
    // =========================================================================

    // N08: Windows uses FirewallHelper port rules instead of macOS Local Network settings.
    inline constexpr bool kSupportsMacLocalNetworkSettings = false;

    inline constexpr uint16_t kDefaultPeerControlPort = 49528u;
    inline constexpr std::array<uint16_t, 2> kFirewallUdpPorts{ 49527u, 49530u };
    inline constexpr std::array<uint16_t, 2> kFirewallTcpPorts{ 49528u, 49529u };

    inline constexpr int kHighLatencyWarningThresholdMs = 20;
    inline constexpr int64_t kDefaultTrustRequestTtlMs = 60000;

    // SoftKvmProtocol.h modifier bit convention (kTriggerMod*)
    inline constexpr uint32_t kModCtrl = 0x01u;
    inline constexpr uint32_t kModAlt = 0x02u;
    inline constexpr uint32_t kModShift = 0x04u;
    inline constexpr uint32_t kModWin = 0x08u;
    inline constexpr uint32_t kModMask = kModCtrl | kModAlt | kModShift | kModWin;

    // Common Win32 virtual-key constants (no <windows.h> needed)
    inline constexpr uint16_t kVkTab = 0x09u;
    inline constexpr uint16_t kVkShift = 0x10u;
    inline constexpr uint16_t kVkControl = 0x11u;
    inline constexpr uint16_t kVkMenu = 0x12u;
    inline constexpr uint16_t kVkCapital = 0x14u;
    inline constexpr uint16_t kVkEscape = 0x1Bu;
    inline constexpr uint16_t kVkSpace = 0x20u;
    inline constexpr uint16_t kVkDelete = 0x2Eu;
    inline constexpr uint16_t kVkD = 0x44u;
    inline constexpr uint16_t kVkK = 0x4Bu;
    inline constexpr uint16_t kVkL = 0x4Cu;
    inline constexpr uint16_t kVkR = 0x52u;
    inline constexpr uint16_t kVkLWin = 0x5Bu;
    inline constexpr uint16_t kVkRWin = 0x5Cu;
    inline constexpr uint16_t kVkF4 = 0x73u;
    inline constexpr uint16_t kVkLShift = 0xA0u;
    inline constexpr uint16_t kVkRMenu = 0xA5u;

    namespace Detail
    {
        inline bool IsAsciiWhitespace(wchar_t ch) noexcept
        {
            return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n';
        }

        inline std::wstring_view TrimWide(std::wstring_view input) noexcept
        {
            while (!input.empty() && IsAsciiWhitespace(input.front()))
            {
                input.remove_prefix(1);
            }
            while (!input.empty() && IsAsciiWhitespace(input.back()))
            {
                input.remove_suffix(1);
            }
            return input;
        }

        inline wchar_t ToLowerAscii(wchar_t ch) noexcept
        {
            if (ch >= L'A' && ch <= L'Z') return static_cast<wchar_t>(ch + (L'a' - L'A'));
            return ch;
        }

        inline bool ContainsCaseInsensitive(std::wstring_view haystack, std::wstring_view needle) noexcept
        {
            if (needle.empty()) return true;
            if (needle.size() > haystack.size()) return false;
            for (size_t i = 0; i + needle.size() <= haystack.size(); ++i)
            {
                bool match = true;
                for (size_t j = 0; j < needle.size(); ++j)
                {
                    if (ToLowerAscii(haystack[i + j]) != ToLowerAscii(needle[j]))
                    {
                        match = false;
                        break;
                    }
                }
                if (match) return true;
            }
            return false;
        }

        inline void AppendCodePoint(std::wstring& out, uint32_t cp)
        {
            if (cp <= 0xFFFFu)
            {
                out.push_back(static_cast<wchar_t>(cp));
                return;
            }
            if constexpr (sizeof(wchar_t) == 2)
            {
                uint32_t const adjusted = cp - 0x10000u;
                out.push_back(static_cast<wchar_t>(0xD800u + ((adjusted >> 10) & 0x3FFu)));
                out.push_back(static_cast<wchar_t>(0xDC00u + (adjusted & 0x3FFu)));
            }
            else
            {
                out.push_back(static_cast<wchar_t>(cp));
            }
        }

        inline std::wstring Utf8ToWide(char const* data, size_t maxLen)
        {
            std::wstring out;
            if (!data) return out;
            size_t len = 0;
            while (len < maxLen && data[len] != '\0') ++len;
            out.reserve(len);
            size_t i = 0;
            while (i < len)
            {
                uint8_t const b0 = static_cast<uint8_t>(data[i]);
                if (b0 < 0x80u)
                {
                    out.push_back(static_cast<wchar_t>(b0));
                    ++i;
                }
                else if ((b0 & 0xE0u) == 0xC0u && i + 1 < len)
                {
                    uint8_t const b1 = static_cast<uint8_t>(data[i + 1]);
                    if ((b1 & 0xC0u) == 0x80u)
                    {
                        AppendCodePoint(out, ((static_cast<uint32_t>(b0 & 0x1Fu)) << 6) | (b1 & 0x3Fu));
                        i += 2;
                    }
                    else
                    {
                        out.push_back(L'\uFFFD');
                        ++i;
                    }
                }
                else if ((b0 & 0xF0u) == 0xE0u && i + 2 < len)
                {
                    uint8_t const b1 = static_cast<uint8_t>(data[i + 1]);
                    uint8_t const b2 = static_cast<uint8_t>(data[i + 2]);
                    if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u)
                    {
                        uint32_t const cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12) |
                                            (static_cast<uint32_t>(b1 & 0x3Fu) << 6) |
                                            static_cast<uint32_t>(b2 & 0x3Fu);
                        AppendCodePoint(out, cp);
                        i += 3;
                    }
                    else
                    {
                        out.push_back(L'\uFFFD');
                        ++i;
                    }
                }
                else if ((b0 & 0xF8u) == 0xF0u && i + 3 < len)
                {
                    uint8_t const b1 = static_cast<uint8_t>(data[i + 1]);
                    uint8_t const b2 = static_cast<uint8_t>(data[i + 2]);
                    uint8_t const b3 = static_cast<uint8_t>(data[i + 3]);
                    if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u)
                    {
                        uint32_t const cp = (static_cast<uint32_t>(b0 & 0x07u) << 18) |
                                            (static_cast<uint32_t>(b1 & 0x3Fu) << 12) |
                                            (static_cast<uint32_t>(b2 & 0x3Fu) << 6) |
                                            static_cast<uint32_t>(b3 & 0x3Fu);
                        AppendCodePoint(out, cp);
                        i += 4;
                    }
                    else
                    {
                        out.push_back(L'\uFFFD');
                        ++i;
                    }
                }
                else
                {
                    out.push_back(L'\uFFFD');
                    ++i;
                }
            }
            return out;
        }

        template <size_t N>
        inline std::wstring Utf8BufferToWide(char const (&buf)[N])
        {
            return Utf8ToWide(buf, N);
        }

        inline std::wstring MakeStableIdFromMonitorTab(TrayProtocol::MonitorTabItem const& tab)
        {
            if (tab.backend == TrayProtocol::DisplayBackend::Smart)
            {
                auto end = std::find(std::begin(tab.id), std::end(tab.id), '\0');
                if (end != std::begin(tab.id) && end < std::end(tab.id) - 1)
                {
                    return L"smart:" + Utf8ToWide(tab.id, static_cast<size_t>(end - std::begin(tab.id)));
                }
                return {};
            }
            auto key = UITransition::Text(tab.stableKey);
            if (!key.empty() && key.size() < std::size(tab.stableKey) - 1)
            {
                return L"external:" + key;
            }
            return {};
        }

        inline bool IsHexDigit(wchar_t ch) noexcept
        {
            return (ch >= L'0' && ch <= L'9') ||
                   (ch >= L'a' && ch <= L'f') ||
                   (ch >= L'A' && ch <= L'F');
        }

        inline bool IsValidIpv4(std::wstring_view host) noexcept
        {
            if (host.empty()) return false;
            int octets = 0;
            size_t i = 0;
            while (i < host.size())
            {
                if (octets >= 4) return false;
                size_t const start = i;
                unsigned value = 0;
                while (i < host.size() && host[i] != L'.')
                {
                    wchar_t const ch = host[i];
                    if (ch < L'0' || ch > L'9') return false;
                    value = value * 10u + static_cast<unsigned>(ch - L'0');
                    if (value > 255u) return false;
                    ++i;
                }
                size_t const len = i - start;
                if (len == 0 || (len > 1 && host[start] == L'0')) return false;
                ++octets;
                if (i < host.size())
                {
                    if (host[i] != L'.') return false;
                    ++i;
                    if (i == host.size()) return false;
                }
            }
            return octets == 4;
        }

        inline bool IsValidScopeId(std::wstring_view scope) noexcept
        {
            if (scope.empty()) return false;
            for (wchar_t ch : scope)
            {
                bool const ok = (ch >= L'0' && ch <= L'9') ||
                                (ch >= L'a' && ch <= L'z') ||
                                (ch >= L'A' && ch <= L'Z') ||
                                ch == L'-' || ch == L'_' || ch == L'.';
                if (!ok) return false;
            }
            return true;
        }

        inline bool CountIpv6Hextets(std::wstring_view side, int& outCount, bool allowIpv4Tail) noexcept
        {
            outCount = 0;
            if (side.empty()) return true;
            size_t i = 0;
            while (i < side.size())
            {
                size_t const start = i;
                while (i < side.size() && side[i] != L':') ++i;
                std::wstring_view const part = side.substr(start, i - start);
                if (part.empty()) return false;
                if (part.find(L'.') != std::wstring_view::npos)
                {
                    if (!allowIpv4Tail || i != side.size()) return false;
                    if (!IsValidIpv4(part)) return false;
                    outCount += 2;
                    return true;
                }
                if (part.size() > 4) return false;
                for (wchar_t ch : part)
                {
                    if (!IsHexDigit(ch)) return false;
                }
                ++outCount;
                if (i < side.size())
                {
                    ++i;
                    if (i == side.size()) return false; // trailing single colon
                }
            }
            return true;
        }

        inline bool IsValidIpv6WithOptionalScope(std::wstring_view input, std::wstring& outAddr, std::wstring& outScope)
        {
            outAddr.clear();
            outScope.clear();
            if (input.empty()) return false;

            std::wstring_view addrPart = input;
            size_t const pctPos = input.find(L'%');
            if (pctPos != std::wstring_view::npos)
            {
                if (input.find(L'%', pctPos + 1) != std::wstring_view::npos) return false;
                std::wstring_view const scopePart = input.substr(pctPos + 1);
                if (!IsValidScopeId(scopePart)) return false;
                outScope.assign(scopePart);
                addrPart = input.substr(0, pctPos);
            }

            if (addrPart.empty()) return false;
            if (addrPart.find(L':') == std::wstring_view::npos) return false;

            size_t const doubleColon = addrPart.find(L"::");
            if (doubleColon != std::wstring_view::npos)
            {
                if (addrPart.find(L"::", doubleColon + 2) != std::wstring_view::npos) return false;
                std::wstring_view const left = addrPart.substr(0, doubleColon);
                std::wstring_view const right = addrPart.substr(doubleColon + 2);
                int leftCount = 0;
                int rightCount = 0;
                if (!CountIpv6Hextets(left, leftCount, false)) return false;
                if (!CountIpv6Hextets(right, rightCount, true)) return false;
                if (leftCount + rightCount >= 8) return false;
            }
            else
            {
                int totalCount = 0;
                if (!CountIpv6Hextets(addrPart, totalCount, true)) return false;
                if (totalCount != 8) return false;
            }

            outAddr.assign(addrPart);
            return true;
        }

        inline std::optional<uint16_t> ParsePort(std::wstring_view portText) noexcept
        {
            if (portText.empty() || portText.size() > 5) return std::nullopt;
            uint32_t value = 0;
            for (wchar_t ch : portText)
            {
                if (ch < L'0' || ch > L'9') return std::nullopt;
                value = value * 10u + static_cast<uint32_t>(ch - L'0');
            }
            if (value == 0u || value > 65535u) return std::nullopt;
            return static_cast<uint16_t>(value);
        }

        inline std::wstring FormatTransportKindLabel(TrayProtocol::PeerTransportKind kind, bool isLinkLocal)
        {
            switch (kind)
            {
            case TrayProtocol::PeerTransportKind::Wired:
                return isLinkLocal
                    ? std::wstring(L"\u6709\u7EBF\u76F4\u8FDE")   // 有线直连
                    : std::wstring(L"\u6709\u7EBF\u8FDE\u63A5");  // 有线连接
            case TrayProtocol::PeerTransportKind::Wifi:
                return std::wstring(L"\u65E0\u7EBF\u8FDE\u63A5"); // 无线连接
            case TrayProtocol::PeerTransportKind::Unknown:
                break;
            }
            return std::wstring(L"\u5C40\u57DF\u7F51");           // 局域网
        }

        inline std::wstring FormatTransportPairLabel(
            TrayProtocol::PeerTransportKind local,
            TrayProtocol::PeerTransportKind remote,
            bool isLinkLocal)
        {
            using Kind = TrayProtocol::PeerTransportKind;
            if (local == Kind::Wired && remote == Kind::Wifi)
            {
                return L"\u672C\u673A\u6709\u7EBF/\u5BF9\u7AEF\u65E0\u7EBF"; // 本机有线/对端无线
            }
            if (local == Kind::Wifi && remote == Kind::Wired)
            {
                return L"\u672C\u673A\u65E0\u7EBF/\u5BF9\u7AEF\u6709\u7EBF"; // 本机无线/对端有线
            }
            if (local == Kind::Wired)
            {
                return isLinkLocal
                    ? std::wstring(L"\u6709\u7EBF\u76F4\u8FDE")
                    : std::wstring(L"\u6709\u7EBF\u8FDE\u63A5");
            }
            if (local == Kind::Wifi)
            {
                return L"\u65E0\u7EBF\u8FDE\u63A5";
            }
            if (remote == Kind::Wired)
            {
                return L"\u6709\u7EBF\u8FDE\u63A5";
            }
            if (remote == Kind::Wifi)
            {
                return L"\u65E0\u7EBF\u8FDE\u63A5";
            }
            return L"\u5C40\u57DF\u7F51\u8FDE\u63A5"; // 局域网连接
        }

        inline bool IsModifierVirtualKey(uint16_t vk) noexcept
        {
            return vk == kVkShift || vk == kVkControl || vk == kVkMenu ||
                   vk == kVkCapital || vk == kVkLWin || vk == kVkRWin ||
                   (vk >= kVkLShift && vk <= kVkRMenu);
        }

        inline bool IsSystemReservedHotkey(uint32_t cleanMod, uint16_t vk) noexcept
        {
            // Alt+F4, Alt+Tab, Alt+Shift+Tab, Alt+Esc
            if (cleanMod == kModAlt && (vk == kVkF4 || vk == kVkTab || vk == kVkEscape)) return true;
            if (cleanMod == (kModAlt | kModShift) && vk == kVkTab) return true;
            // Ctrl+Alt+Del, Ctrl+Shift+Esc, Ctrl+Esc
            if (cleanMod == (kModCtrl | kModAlt) && vk == kVkDelete) return true;
            if (cleanMod == (kModCtrl | kModShift) && vk == kVkEscape) return true;
            if (cleanMod == kModCtrl && vk == kVkEscape) return true;
            // Win+L, Win+D, Win+R, Win+Tab, Win+Space
            if (cleanMod == kModWin &&
                (vk == kVkL || vk == kVkD || vk == kVkR || vk == kVkTab || vk == kVkSpace))
            {
                return true;
            }
            return false;
        }
    } // namespace Detail

    // =========================================================================
    // A. M3 Multi-Node Link & Shared Displays (N01-N08, Peer-01..03, D14)
    // =========================================================================

    // D14 forward-looking slot for future AI agent sessions.
    // Remains std::nullopt when inactive; UI must never render a placeholder.
    struct ActiveAgentSessionSlot
    {
        std::wstring sessionId;
        std::wstring agentLabel;
        std::wstring stateLabel;

        bool IsEmpty() const noexcept
        {
            return sessionId.empty() && agentLabel.empty() && stateLabel.empty();
        }

        bool operator==(ActiveAgentSessionSlot const&) const = default;
    };

    enum class PeerNodeState : uint8_t
    {
        Connected = 0,
        Connecting,
        Reconnecting,
        Offline,
        Discovered,
        TrustedHistory
    };

    struct PeerSummary
    {
        std::wstring hostId;
        std::wstring hostName;
        std::wstring os;
        PeerNodeState state{PeerNodeState::Offline};
        std::wstring activeIp;
        std::wstring localTransportLabel;
        std::wstring remoteTransportLabel;
        std::optional<int> rttMs{};
        bool isWired{false};
        bool isLinkLocal{false};
        std::optional<int> mousePollingRateHz{};
        bool isHighLatencyWarning{false};
        int trustedSlotIndex{-1};
        int discoveredIndex{-1};
        std::optional<ActiveAgentSessionSlot> activeAgentSession{};

        bool operator==(PeerSummary const&) const = default;
    };

    struct PeerDirectoryModel
    {
        std::vector<PeerSummary> peers;
        bool isScanning{false};
        std::wstring localHostId;
        std::wstring localHostName;
        std::wstring errorMessage;

        PeerSummary const* ActivePeer() const noexcept
        {
            for (auto const& peer : peers)
            {
                if (peer.state == PeerNodeState::Connected ||
                    peer.state == PeerNodeState::Connecting ||
                    peer.state == PeerNodeState::Reconnecting ||
                    peer.state == PeerNodeState::Offline)
                {
                    return &peer;
                }
            }
            return nullptr;
        }

        std::vector<PeerSummary> TrustedHistoryPeers() const
        {
            std::vector<PeerSummary> out;
            for (auto const& peer : peers)
            {
                if (peer.state == PeerNodeState::TrustedHistory) out.push_back(peer);
            }
            return out;
        }

        std::vector<PeerSummary> DiscoveredPeers() const
        {
            std::vector<PeerSummary> out;
            for (auto const& peer : peers)
            {
                if (peer.state == PeerNodeState::Discovered) out.push_back(peer);
            }
            return out;
        }

        bool operator==(PeerDirectoryModel const&) const = default;
    };

    inline PeerDirectoryModel ProjectPeerDirectory(
        TrayProtocol::Snapshot const& snap,
        std::optional<ActiveAgentSessionSlot> const& activeAgentSession = std::nullopt)
    {
        PeerDirectoryModel dir{};
        dir.isScanning = snap.peerIsScanning;
        dir.localHostId = Detail::Utf8BufferToWide(snap.peerLocalHostId);
        dir.localHostName = UITransition::Text(snap.peerLocalHostName);
        dir.errorMessage = UITransition::Text(snap.peerErrorMessage);

        std::wstring const activeHostId = Detail::Utf8BufferToWide(snap.peerHostId);
        std::wstring const activeHostName = UITransition::Text(snap.peerHostName);
        bool const hasActivePeer =
            snap.peerPaired ||
            snap.peerControlConnected ||
            snap.peerStatus == TrayProtocol::PeerLinkStatus::Connected ||
            snap.peerStatus == TrayProtocol::PeerLinkStatus::Connecting ||
            !activeHostId.empty();

        if (hasActivePeer)
        {
            PeerSummary active{};
            active.hostId = activeHostId;
            active.hostName = activeHostName;
            active.os = Detail::Utf8BufferToWide(snap.peerOs);
            active.activeIp = Detail::Utf8BufferToWide(snap.peerActiveIp);
            active.isLinkLocal = snap.peerIsLinkLocal || snap.peerRemoteIsLinkLocal;
            active.localTransportLabel = Detail::FormatTransportKindLabel(snap.peerLocalTransport, snap.peerIsLinkLocal);
            active.remoteTransportLabel = Detail::FormatTransportKindLabel(snap.peerRemoteTransport, snap.peerRemoteIsLinkLocal);
            active.rttMs = (snap.peerRttMs >= 0) ? std::optional<int>(snap.peerRttMs) : std::nullopt;
            if (snap.kvmPollingRateHz > 0)
            {
                active.mousePollingRateHz = snap.kvmPollingRateHz;
            }

            if (snap.peerControlConnected || snap.peerStatus == TrayProtocol::PeerLinkStatus::Connected)
            {
                active.state = PeerNodeState::Connected;
            }
            else if (snap.peerStatus == TrayProtocol::PeerLinkStatus::Connecting)
            {
                active.state = snap.peerPaired ? PeerNodeState::Reconnecting : PeerNodeState::Connecting;
            }
            else
            {
                active.state = PeerNodeState::Offline;
            }

            using Kind = TrayProtocol::PeerTransportKind;
            bool const mixedTransport =
                (snap.peerLocalTransport == Kind::Wired && snap.peerRemoteTransport == Kind::Wifi) ||
                (snap.peerLocalTransport == Kind::Wifi && snap.peerRemoteTransport == Kind::Wired);
            active.isWired =
                snap.peerIsWired ||
                (snap.peerLocalTransport == Kind::Wired && snap.peerRemoteTransport != Kind::Wifi);
            active.isHighLatencyWarning =
                (active.state == PeerNodeState::Connected) &&
                ((active.rttMs.has_value() && *active.rttMs >= kHighLatencyWarningThresholdMs) || mixedTransport);

            if (activeAgentSession.has_value() && !activeAgentSession->IsEmpty())
            {
                active.activeAgentSession = activeAgentSession;
            }
            dir.peers.push_back(std::move(active));
        }

        // Historical trusted slots: strictly filter out active peerHostId.
        int const trustedCount = std::clamp(snap.trustedPeerCount, 0, TrayProtocol::MaxTrustedPeers);
        for (int i = 0; i < trustedCount; ++i)
        {
            auto const& slot = snap.trustedPeers[i];
            std::wstring const slotHostId = Detail::Utf8BufferToWide(slot.hostId);
            std::wstring const slotHostName = UITransition::Text(slot.hostName);
            if (slotHostId.empty() && slotHostName.empty()) continue;
            if (!activeHostId.empty() && slotHostId == activeHostId) continue;

            PeerSummary history{};
            history.hostId = slotHostId;
            history.hostName = slotHostName;
            history.os = Detail::Utf8BufferToWide(slot.os);
            history.state = PeerNodeState::TrustedHistory;
            history.activeIp = Detail::Utf8BufferToWide(slot.lastIp);
            history.trustedSlotIndex = i;
            dir.peers.push_back(std::move(history));
        }

        // Discovered hosts
        int const discoveredCount = std::clamp(snap.peerDiscoveredCount, 0, TrayProtocol::MaxPeerDiscoveredHosts);
        for (int i = 0; i < discoveredCount; ++i)
        {
            auto const& item = snap.peerDiscovered[i];
            std::wstring const discHostId = Detail::Utf8BufferToWide(item.hostId);
            std::wstring const discHostName = UITransition::Text(item.hostName);
            if (discHostId.empty() && discHostName.empty() && item.ip[0] == '\0') continue;
            if (snap.peerControlConnected && !activeHostId.empty() && discHostId == activeHostId) continue;

            PeerSummary disc{};
            disc.hostId = discHostId;
            disc.hostName = discHostName;
            disc.os = Detail::Utf8BufferToWide(item.os);
            disc.state = PeerNodeState::Discovered;
            disc.activeIp = Detail::Utf8BufferToWide(item.ip);
            disc.isLinkLocal = item.isLinkLocal;
            disc.isWired = item.isWiredHint;
            disc.rttMs = (item.rttMs >= 0) ? std::optional<int>(item.rttMs) : std::nullopt;
            disc.discoveredIndex = i;
            dir.peers.push_back(std::move(disc));
        }

        return dir;
    }

    // N01: Manual IPv4 / IPv6 (with optional :port and %scope) validation with explicit commit draft.
    struct ManualConnectValidationResult
    {
        bool isValid{false};
        std::wstring normalizedHost;
        std::wstring scopeId;
        uint16_t port{kDefaultPeerControlPort};
        bool isIpv6{false};
        std::wstring errorMessage;

        bool operator==(ManualConnectValidationResult const&) const = default;
    };

    class ManualConnectValidator
    {
    public:
        static ManualConnectValidationResult Validate(std::wstring_view rawInput)
        {
            ManualConnectValidationResult result{};
            std::wstring_view const trimmed = Detail::TrimWide(rawInput);
            if (trimmed.empty())
            {
                result.errorMessage = L"\u8BF7\u8F93\u5165\u5BF9\u7AEF IPv4 \u6216 IPv6 \u5730\u5740"; // 请输入对端 IPv4 或 IPv6 地址
                return result;
            }
            for (wchar_t ch : trimmed)
            {
                if (Detail::IsAsciiWhitespace(ch))
                {
                    result.errorMessage = L"\u5730\u5740\u4E0D\u80FD\u5305\u542B\u7A7A\u683C"; // 地址不能包含空格
                    return result;
                }
            }

            // Bracketed IPv6: [addr] or [addr]:port or [addr%scope]:port
            if (trimmed.front() == L'[')
            {
                size_t const closeBracket = trimmed.find(L']');
                if (closeBracket == std::wstring_view::npos)
                {
                    result.errorMessage = L"IPv6 \u5730\u5740\u7F3A\u5C11\u53F3\u65B9\u62EC\u53F7"; // IPv6 地址缺少右方括号
                    return result;
                }
                std::wstring_view const inside = trimmed.substr(1, closeBracket - 1);
                std::wstring_view const tail = trimmed.substr(closeBracket + 1);
                std::wstring addr;
                std::wstring scope;
                if (!Detail::IsValidIpv6WithOptionalScope(inside, addr, scope))
                {
                    result.errorMessage = L"IPv6 \u5730\u5740\u683C\u5F0F\u65E0\u6548"; // IPv6 地址格式无效
                    return result;
                }
                uint16_t port = kDefaultPeerControlPort;
                if (!tail.empty())
                {
                    if (tail.front() != L':')
                    {
                        result.errorMessage = L"IPv6 \u7AEF\u53E3\u683C\u5F0F\u65E0\u6548"; // IPv6 端口格式无效
                        return result;
                    }
                    auto parsedPort = Detail::ParsePort(tail.substr(1));
                    if (!parsedPort.has_value())
                    {
                        result.errorMessage = L"\u7AEF\u53E3\u53F7\u987B\u5728 1\u201365535 \u4E4B\u95F4"; // 端口号须在 1–65535 之间
                        return result;
                    }
                    port = *parsedPort;
                }
                result.isValid = true;
                result.isIpv6 = true;
                result.normalizedHost = std::move(addr);
                result.scopeId = std::move(scope);
                result.port = port;
                return result;
            }

            // Unbracketed IPv6 (contains >= 2 colons)
            size_t const firstColon = trimmed.find(L':');
            if (firstColon != std::wstring_view::npos &&
                trimmed.find(L':', firstColon + 1) != std::wstring_view::npos)
            {
                std::wstring addr;
                std::wstring scope;
                if (!Detail::IsValidIpv6WithOptionalScope(trimmed, addr, scope))
                {
                    result.errorMessage = L"IPv6 \u5730\u5740\u683C\u5F0F\u65E0\u6548";
                    return result;
                }
                result.isValid = true;
                result.isIpv6 = true;
                result.normalizedHost = std::move(addr);
                result.scopeId = std::move(scope);
                result.port = kDefaultPeerControlPort;
                return result;
            }

            // IPv4 with optional :port
            std::wstring_view hostPart = trimmed;
            uint16_t port = kDefaultPeerControlPort;
            if (firstColon != std::wstring_view::npos)
            {
                hostPart = trimmed.substr(0, firstColon);
                auto parsedPort = Detail::ParsePort(trimmed.substr(firstColon + 1));
                if (!parsedPort.has_value())
                {
                    result.errorMessage = L"\u7AEF\u53E3\u53F7\u987B\u5728 1\u201365535 \u4E4B\u95F4";
                    return result;
                }
                port = *parsedPort;
            }

            if (!Detail::IsValidIpv4(hostPart))
            {
                result.errorMessage = L"IPv4 \u5730\u5740\u683C\u5F0F\u65E0\u6548"; // IPv4 地址格式无效
                return result;
            }

            result.isValid = true;
            result.isIpv6 = false;
            result.normalizedHost.assign(hostPart);
            result.port = port;
            return result;
        }

        void SetDraft(std::wstring draft)
        {
            draftInput_ = std::move(draft);
            lastValidation_.reset();
        }

        std::wstring const& Draft() const noexcept { return draftInput_; }
        std::optional<ManualConnectValidationResult> const& LastValidation() const noexcept { return lastValidation_; }
        std::optional<ManualConnectValidationResult> const& LastCommitted() const noexcept { return lastCommitted_; }

        std::optional<ManualConnectValidationResult> Commit()
        {
            auto check = Validate(draftInput_);
            lastValidation_ = check;
            if (!check.isValid) return std::nullopt;
            lastCommitted_ = check;
            return check;
        }

    private:
        std::wstring draftInput_{};
        std::optional<ManualConnectValidationResult> lastValidation_{};
        std::optional<ManualConnectValidationResult> lastCommitted_{};
    };

    // N02: Inbound trust request state machine.
    enum class TrustDecisionAction : uint8_t
    {
        NoAction = 0,
        Approve,
        Reject
    };

    struct PendingTrustRequestModel
    {
        bool hasRequest{false};
        std::wstring hostId;
        std::wstring hostName;
        std::wstring os;
        std::wstring ip;
        int64_t receivedAtMs{0};
        int64_t expiresAtMs{0};

        static PendingTrustRequestModel FromSnapshot(
            TrayProtocol::Snapshot const& snap,
            int64_t nowMs,
            int64_t ttlMs = kDefaultTrustRequestTtlMs)
        {
            PendingTrustRequestModel model{};
            if (!snap.hasPendingTrust) return model;
            model.hasRequest = true;
            model.hostId = Detail::Utf8BufferToWide(snap.pendingTrustHostId);
            model.hostName = UITransition::Text(snap.pendingTrustHostName);
            model.os = Detail::Utf8BufferToWide(snap.pendingTrustOs);
            model.ip = Detail::Utf8BufferToWide(snap.pendingTrustIp);
            model.receivedAtMs = nowMs;
            model.expiresAtMs = nowMs + (ttlMs > 0 ? ttlMs : 0);
            return model;
        }

        bool IsExpired(int64_t nowMs) const noexcept
        {
            return !hasRequest || nowMs >= expiresAtMs;
        }

        bool CanApprove(int64_t nowMs) const noexcept
        {
            return hasRequest && !hostId.empty() && nowMs < expiresAtMs;
        }

        // Dismissing window or switching page NEVER approves on the user's behalf.
        TrustDecisionAction OnWindowOrPageDismissed() const noexcept
        {
            return TrustDecisionAction::NoAction;
        }

        TrustDecisionAction RequestApprove(int64_t nowMs) const noexcept
        {
            return CanApprove(nowMs) ? TrustDecisionAction::Approve : TrustDecisionAction::NoAction;
        }

        TrustDecisionAction RequestReject() const noexcept
        {
            return hasRequest ? TrustDecisionAction::Reject : TrustDecisionAction::NoAction;
        }

        bool operator==(PendingTrustRequestModel const&) const = default;
    };

    // N03 / N04: Windows PeerUnpair real semantics guardrails.
    enum class PeerDisconnectKind : uint8_t
    {
        UnpairActivePeerKeepingHistorySlots = 0,
        RemoveTrustedSlot
    };

    struct PeerConfirmPrompt
    {
        PeerDisconnectKind kind{PeerDisconnectKind::UnpairActivePeerKeepingHistorySlots};
        std::wstring title;
        std::wstring message;
        std::wstring confirmButtonLabel;
        std::wstring cancelButtonLabel;
        bool sendsUnpairNotify{false};
        bool preservesHistorySlots{false};
        bool requiresExplicitConfirm{true};

        bool operator==(PeerConfirmPrompt const&) const = default;
    };

    inline PeerConfirmPrompt BuildUnpairWarningPrompt(std::wstring const& hostName)
    {
        std::wstring const label = hostName.empty()
            ? std::wstring(L"\u5F53\u524D\u5BF9\u7AEF\u4E3B\u673A") // 当前对端主机
            : hostName;
        PeerConfirmPrompt prompt{};
        prompt.kind = PeerDisconnectKind::UnpairActivePeerKeepingHistorySlots;
        prompt.title = L"\u89E3\u7ED1\u5E76\u65AD\u5F00 " + label; // 解绑并断开 <host>
        prompt.message =
            L"Windows \u7AEF\u65AD\u5F00\u5C06\u6267\u884C PeerUnpair\uFF1A"
            L"\u5411 " + label +
            L" \u53D1\u9001\u89E3\u7ED1\u901A\u77E5\u5E76\u89E3\u9664\u5F53\u524D\u6D3B\u52A8\u914D\u5BF9\u8FDE\u63A5"
            L"\uFF08\u975E\u7EAF\u4E34\u65F6\u4F11\u7720\uFF09\uFF0C"
            L"\u540C\u65F6\u4FDD\u7559\u5386\u53F2\u4FE1\u4EFB\u5217\u8868\u69FD\u4F4D\u4EE5\u4FBF\u540E\u7EED\u91CD\u65B0\u5207\u56DE\u3002";
        prompt.confirmButtonLabel = L"\u89E3\u7ED1\u5E76\u65AD\u5F00"; // 解绑并断开
        prompt.cancelButtonLabel = L"\u53D6\u6D88";                      // 取消
        prompt.sendsUnpairNotify = true;
        prompt.preservesHistorySlots = true;
        prompt.requiresExplicitConfirm = true;
        return prompt;
    }

    inline PeerConfirmPrompt BuildRemoveTrustedSlotPrompt(
        std::wstring const& hostName,
        std::wstring const& hostId)
    {
        std::wstring const label = hostName.empty()
            ? (hostId.empty() ? std::wstring(L"\u8BE5\u4FE1\u4EFB\u4E3B\u673A") : hostId)
            : hostName;
        std::wstring const idSuffix = hostId.empty() ? std::wstring{} : (L" (" + hostId + L")");

        PeerConfirmPrompt prompt{};
        prompt.kind = PeerDisconnectKind::RemoveTrustedSlot;
        prompt.title = L"\u79FB\u9664\u4FE1\u4EFB\u8BBE\u5907 " + label; // 移除信任设备 <host>
        prompt.message =
            L"\u786E\u8BA4\u4ECE\u5386\u53F2\u4FE1\u4EFB\u5217\u8868\u79FB\u9664 " + label + idSuffix +
            L"\uFF1F\u79FB\u9664\u540E\u5C06\u4E0D\u518D\u81EA\u52A8\u91CD\u8FDE\uFF0C"
            L"\u4E0B\u6B21\u8FDE\u63A5\u9700\u8981\u91CD\u65B0\u914D\u5BF9\u6388\u6743\u3002";
        prompt.confirmButtonLabel = L"\u79FB\u9664"; // 移除
        prompt.cancelButtonLabel = L"\u53D6\u6D88";  // 取消
        prompt.sendsUnpairNotify = false;
        prompt.preservesHistorySlots = false;
        prompt.requiresExplicitConfirm = true;
        return prompt;
    }

    inline std::wstring BuildSwitchTrustedSlotNotice(std::wstring const& targetHostName)
    {
        std::wstring const label = targetHostName.empty()
            ? std::wstring(L"\u76EE\u6807\u4E3B\u673A")
            : targetHostName;
        return L"\u5207\u6362\u81F3 " + label +
               L" \u5C06\u6682\u505C\u6216\u4E2D\u6B62\u65E7\u4E3B\u673A\u7684\u5728\u9014\u4F20\u8F93\uFF0C"
               L"\u5E76\u6E05\u7406\u65E7\u4F1A\u8BDD\u7684\u952E\u9F20\u8F93\u5165\u72B6\u6001\u3002";
    }

    // N06 / N07: Shared display ownership, relay pull-back, and yield disambiguation.
    enum class SharedDisplayOwnership : uint8_t
    {
        Local = 0,
        PeerOccupied,
        PullingBack,
        RelayUnavailable,
        Failed
    };

    enum class DisplayYieldState : uint8_t
    {
        ActiveLocal = 0,
        PeerOccupiedAutoYield,
        ManualSoftDisconnect,
        BrightnessZero
    };

    struct SharedDisplayItemState
    {
        std::wstring stableKey;
        std::wstring name;
        DisplayYieldState yieldState{DisplayYieldState::ActiveLocal};
        bool canPullBackViaRelay{false};
        std::wstring explanation;

        bool operator==(SharedDisplayItemState const&) const = default;
    };

    struct SharedDisplayRelayModel
    {
        SharedDisplayOwnership ownership{SharedDisplayOwnership::Local};
        bool canRelayPullBackToLocal{false};
        std::wstring monitorName;
        std::wstring statusMessage;
        std::wstring oneWayFallbackHint;
        std::vector<SharedDisplayItemState> displays;

        bool operator==(SharedDisplayRelayModel const&) const = default;
    };

    inline SharedDisplayRelayModel ProjectSharedDisplayRelay(
        TrayProtocol::Snapshot const& snap,
        bool isPullingBack = false,
        bool lastPullBackFailed = false)
    {
        SharedDisplayRelayModel model{};
        model.canRelayPullBackToLocal = snap.canRelayPullBackToLocal;
        model.monitorName = UITransition::Text(snap.relayPullBackMonitorName);
        model.statusMessage = UITransition::Text(snap.relayStatusMessage);

        bool anyAutoYield = false;
        int const monCount = std::clamp(snap.monitorCount, 0, TrayProtocol::MaxMonitors);
        model.displays.reserve(static_cast<size_t>(monCount));
        for (int i = 0; i < monCount; ++i)
        {
            auto const& tab = snap.monitors[i];
            SharedDisplayItemState item{};
            item.stableKey = Detail::MakeStableIdFromMonitorTab(tab);
            item.name = UITransition::Text(tab.name);

            if (tab.isAutoSoftDisconnected)
            {
                anyAutoYield = true;
                item.yieldState = DisplayYieldState::PeerOccupiedAutoYield;
                item.canPullBackViaRelay = snap.canRelayPullBackToLocal;
                item.explanation = snap.canRelayPullBackToLocal
                    ? std::wstring(L"\u5F02\u673A\u5360\u7528\u81EA\u52A8\u907F\u8BA9\uFF0C\u53EF\u901A\u8FC7\u4E2D\u7EE7\u5207\u56DE\u672C\u673A")
                    : std::wstring(L"\u5F02\u673A\u5360\u7528\u81EA\u52A8\u907F\u8BA9\uFF0C\u5F53\u524D\u65E0\u4E2D\u7EE7\uFF0C\u8BF7\u5728\u663E\u793A\u5668\u7269\u7406\u6309\u952E\u5207\u56DE");
            }
            else if (tab.isManualSoftDisconnected)
            {
                item.yieldState = DisplayYieldState::ManualSoftDisconnect;
                item.canPullBackViaRelay = false;
                item.explanation = L"\u5DF2\u624B\u52A8\u8F6F\u65AD\u5F00\uFF0C\u53EF\u5728\u663E\u793A\u5668\u8BBE\u7F6E\u4E2D\u6062\u590D";
            }
            else if (i == snap.selectedMonitor &&
                     (snap.isScreenOff ||
                      (snap.backlightAvailability == TrayProtocol::BacklightAvailability::Known &&
                       snap.backlight == 0)))
            {
                item.yieldState = DisplayYieldState::BrightnessZero;
                item.canPullBackViaRelay = false;
                item.explanation = L"\u5F53\u524D\u4EAE\u5EA6\u5DF2\u5F52\u96F6\u6216\u8F6F\u7184\u5C4F\uFF0C\u975E\u5F02\u673A\u5360\u7528";
            }
            else
            {
                item.yieldState = DisplayYieldState::ActiveLocal;
                item.canPullBackViaRelay = false;
                item.explanation = L"\u672C\u673A\u6B63\u5E38\u8F93\u51FA\u4E2D";
            }
            model.displays.push_back(std::move(item));
        }

        if (lastPullBackFailed)
        {
            model.ownership = SharedDisplayOwnership::Failed;
        }
        else if (isPullingBack)
        {
            model.ownership = SharedDisplayOwnership::PullingBack;
        }
        else if (anyAutoYield)
        {
            model.ownership = snap.canRelayPullBackToLocal
                ? SharedDisplayOwnership::PeerOccupied
                : SharedDisplayOwnership::RelayUnavailable;
        }
        else if (snap.canRelayPullBackToLocal)
        {
            model.ownership = SharedDisplayOwnership::PeerOccupied;
        }
        else if (!model.monitorName.empty())
        {
            model.ownership = SharedDisplayOwnership::RelayUnavailable;
        }
        else
        {
            model.ownership = SharedDisplayOwnership::Local;
        }

        if (model.ownership == SharedDisplayOwnership::RelayUnavailable)
        {
            model.oneWayFallbackHint =
                L"\u5F53\u524D\u4E0D\u652F\u6301\u8FDC\u7AEF DDC \u4E2D\u7EE7\uFF0C\u8BF7\u901A\u8FC7\u663E\u793A\u5668\u7269\u7406\u8F93\u5165\u6E90\u6309\u952E\u5355\u5411\u5207\u56DE\u672C\u673A\u3002";
        }
        return model;
    }

    // N08: Windows firewall rule status.
    enum class FirewallAccessState : uint8_t
    {
        NotAllowed = 0,
        Busy,
        Allowed,
        Failed
    };

    inline constexpr FirewallAccessState ProjectFirewallAccessState(
        TrayProtocol::Snapshot const& snap,
        bool lastActionFailed = false) noexcept
    {
        if (snap.kvmFirewallBusy) return FirewallAccessState::Busy;
        if (lastActionFailed) return FirewallAccessState::Failed;
        if (snap.kvmFirewallAllowed) return FirewallAccessState::Allowed;
        return FirewallAccessState::NotAllowed;
    }

    inline std::wstring DescribeFirewallPorts()
    {
        return L"UDP 49527 / TCP 49528-49529 / UDP 49530";
    }

    // =========================================================================
    // B. M4 Cross-Screen KVM & Emergency Reclaim (K01-K08, Peer-04..07)
    // =========================================================================

    // K01: Five-state KVM session model (never collapsed into a single bool).
    enum class KvmSessionMode : uint8_t
    {
        NoPeer = 0,
        Disabled,
        Open,
        LockedCurrentScreen,
        Reclaimed
    };

    inline constexpr KvmSessionMode ResolveKvmSessionMode(
        TrayProtocol::Snapshot const& snap,
        bool emergencyReclaimedHint = false) noexcept
    {
        if (!snap.peerControlConnected) return KvmSessionMode::NoPeer;
        if (emergencyReclaimedHint) return KvmSessionMode::Reclaimed;
        if (!snap.kvmEnabled || snap.kvmState == 0) return KvmSessionMode::Disabled;
        if (snap.kvmCursorLockedOnPeer || snap.kvmState == 1) return KvmSessionMode::LockedCurrentScreen;
        if (snap.kvmCrossingActive || snap.kvmState == 2 || snap.kvmState == 3) return KvmSessionMode::Open;
        return KvmSessionMode::Disabled;
    }

    inline constexpr bool CanToggleCursorLock(KvmSessionMode mode) noexcept
    {
        return mode == KvmSessionMode::Open || mode == KvmSessionMode::LockedCurrentScreen;
    }

    inline constexpr KvmSessionMode OnPeerDisconnectedOrSwitched(
        KvmSessionMode /*previous*/,
        bool peerStillConnected = false) noexcept
    {
        return peerStillConnected ? KvmSessionMode::Disabled : KvmSessionMode::NoPeer;
    }

    // K02: Hotkey recorder & conflict validation (Base-08: never swallows 3xEsc reclaim).
    struct KvmHotkeySpec
    {
        uint32_t modMask{kModCtrl | kModAlt};
        uint16_t vk{kVkK};

        constexpr KvmHotkeySpec Normalized() const noexcept
        {
            return {modMask & kModMask, vk};
        }

        constexpr bool operator==(KvmHotkeySpec const&) const noexcept = default;
    };

    inline constexpr KvmHotkeySpec kDefaultKvmToggleHotkey{kModCtrl | kModAlt, kVkK};

    enum class HotkeyValidationError : uint8_t
    {
        None = 0,
        EmptyKey,
        ModifierOnly,
        BareEscapeForbidden,
        MissingModifier,
        SystemReserved,
        ConflictWithExisting
    };

    enum class RecorderEscapeResult : uint8_t
    {
        Ignored = 0,
        CancelledRecordingKeepOld,
        PassthroughEmergencyReclaim
    };

    class KvmHotkeyRecorderMachine
    {
    public:
        explicit KvmHotkeyRecorderMachine(KvmHotkeySpec initial = kDefaultKvmToggleHotkey) noexcept
            : committed_(initial.Normalized())
        {}

        static HotkeyValidationError Validate(
            KvmHotkeySpec const& candidate,
            std::vector<KvmHotkeySpec> const& existingHotkeys = {}) noexcept
        {
            uint32_t const cleanMod = candidate.modMask & kModMask;
            uint16_t const vk = candidate.vk;
            if (vk == 0u || vk > 0xFEu) return HotkeyValidationError::EmptyKey;
            if (Detail::IsModifierVirtualKey(vk)) return HotkeyValidationError::ModifierOnly;
            if (vk == kVkEscape && cleanMod == 0u) return HotkeyValidationError::BareEscapeForbidden;
            if (cleanMod == 0u) return HotkeyValidationError::MissingModifier;
            if (Detail::IsSystemReservedHotkey(cleanMod, vk)) return HotkeyValidationError::SystemReserved;

            for (auto const& existing : existingHotkeys)
            {
                auto const norm = existing.Normalized();
                if (norm.modMask == cleanMod && norm.vk == vk)
                {
                    return HotkeyValidationError::ConflictWithExisting;
                }
            }
            return HotkeyValidationError::None;
        }

        void BeginRecording() noexcept
        {
            recording_ = true;
            draft_.reset();
            lastError_ = HotkeyValidationError::None;
        }

        HotkeyValidationError CommitCandidate(
            KvmHotkeySpec const& candidate,
            std::vector<KvmHotkeySpec> const& existingHotkeys = {}) noexcept
        {
            auto const normalized = candidate.Normalized();
            auto const err = Validate(normalized, existingHotkeys);
            lastError_ = err;
            if (err != HotkeyValidationError::None)
            {
                draft_ = normalized;
                return err;
            }
            committed_ = normalized;
            draft_.reset();
            recording_ = false;
            return HotkeyValidationError::None;
        }

        // Single Esc cancels recording & retains committed hotkey (never closes settings window).
        // Triple Esc emergency reclaim MUST pass through (Base-08).
        RecorderEscapeResult HandleEscape(bool isTripleEscReclaim) noexcept
        {
            if (isTripleEscReclaim)
            {
                if (recording_)
                {
                    recording_ = false;
                    draft_.reset();
                    lastError_ = HotkeyValidationError::None;
                }
                return RecorderEscapeResult::PassthroughEmergencyReclaim;
            }
            if (recording_)
            {
                recording_ = false;
                draft_.reset();
                lastError_ = HotkeyValidationError::None;
                return RecorderEscapeResult::CancelledRecordingKeepOld;
            }
            return RecorderEscapeResult::Ignored;
        }

        void CancelOnPageLeave() noexcept
        {
            recording_ = false;
            draft_.reset();
            lastError_ = HotkeyValidationError::None;
        }

        void RestoreDefault() noexcept
        {
            committed_ = kDefaultKvmToggleHotkey;
            draft_.reset();
            recording_ = false;
            lastError_ = HotkeyValidationError::None;
        }

        constexpr bool IsRecording() const noexcept { return recording_; }
        constexpr KvmHotkeySpec Committed() const noexcept { return committed_; }
        std::optional<KvmHotkeySpec> const& Draft() const noexcept { return draft_; }
        constexpr HotkeyValidationError LastError() const noexcept { return lastError_; }

    private:
        KvmHotkeySpec committed_{kDefaultKvmToggleHotkey};
        std::optional<KvmHotkeySpec> draft_{};
        bool recording_{false};
        HotkeyValidationError lastError_{HotkeyValidationError::None};
    };

    // K04: Read-only key mapping table (homogeneous Win<->Win vs cross-OS Win<->Mac).
    struct KeyMappingRow
    {
        std::wstring localKey;
        std::wstring remoteKey;
        std::wstring note;
        bool isReadOnly{true};

        bool operator==(KeyMappingRow const&) const = default;
    };

    inline std::vector<KeyMappingRow> BuildKeyMappingRows(std::wstring_view peerOs)
    {
        bool const peerIsMac =
            Detail::ContainsCaseInsensitive(peerOs, L"mac") ||
            Detail::ContainsCaseInsensitive(peerOs, L"darwin");

        if (peerIsMac)
        {
            return {
                {L"Win",       L"Command / Option", L"\u968F\u4E92\u6362\u8BBE\u7F6E\u5BF9\u5E94 macOS \u4E3B\u4FEE\u9970\u952E", true},
                {L"Alt",       L"Option / Command", L"\u968F\u4E92\u6362\u8BBE\u7F6E\u5BF9\u5E94 macOS \u526F\u4FEE\u9970\u952E", true},
                {L"Ctrl",      L"Control",          L"\u76F4\u901A\u6620\u5C04\u81F3 Control",                                       true},
                {L"Shift",     L"Shift",            L"\u76F4\u901A",                                                                 true},
                {L"Backspace", L"Delete",           L"\u5411\u540E\u5220\u9664",                                                     true},
                {L"Delete",    L"Forward Delete",   L"\u5411\u524D\u5220\u9664",                                                     true},
            };
        }
        return {
            {L"Win",   L"Win",   L"\u540C\u6784\u76F4\u901A", true},
            {L"Alt",   L"Alt",   L"\u540C\u6784\u76F4\u901A", true},
            {L"Ctrl",  L"Ctrl",  L"\u540C\u6784\u76F4\u901A", true},
            {L"Shift", L"Shift", L"\u540C\u6784\u76F4\u901A", true},
        };
    }

    // K06: Windows elevated input service 8-state diagnostic model (decoupled from pairing).
    enum class InputServiceStatus : uint8_t
    {
        NotInstalled = 0,
        InstalledStopped,
        RunningDisconnected,
        Available,
        UpdateAvailable,
        UpdateRequired,
        Busy,
        UipiBlocked
    };

    struct InputServiceDiagnosticModel
    {
        InputServiceStatus status{InputServiceStatus::NotInstalled};
        bool isInstalled{false};
        bool isRunning{false};
        bool isConnected{false};
        bool hasUiAccess{false};
        bool isBusy{false};
        bool uipiBlocked{false};
        bool canEnableOrStart{false};
        bool canUpdate{false};
        bool decoupledFromPairing{true};
        std::wstring statusLabel;
        std::wstring actionHint;

        bool operator==(InputServiceDiagnosticModel const&) const = default;
    };

    inline InputServiceDiagnosticModel ProjectInputServiceDiagnostic(TrayProtocol::Snapshot const& snap)
    {
        InputServiceDiagnosticModel model{};
        model.isInstalled = snap.kvmInputServiceInstalled;
        model.isRunning = snap.kvmInputServiceRunning;
        model.isConnected = snap.kvmInputServiceConnected;
        model.hasUiAccess = snap.kvmInputServiceUiAccess;
        model.isBusy = snap.kvmInputServiceBusy;
        model.uipiBlocked = snap.kvmUipiBlockedHint;
        model.decoupledFromPairing = true;

        uint8_t const updateState = snap.kvmInputServiceUpdateState;
        bool const compatUpdate = (updateState == 2u);
        bool const requiredUpdate = (updateState == 3u);

        if (model.isBusy)
        {
            model.status = InputServiceStatus::Busy;
            model.statusLabel = L"\u5904\u7406\u4E2D";
            model.actionHint = L"\u6B63\u5728\u64CD\u4F5C\u7CFB\u7EDF\u8F93\u5165\u670D\u52A1\uFF0C\u8BF7\u7A0D\u5019\u3002";
        }
        else if (requiredUpdate)
        {
            model.status = InputServiceStatus::UpdateRequired;
            model.canUpdate = true;
            model.statusLabel = L"\u5FC5\u987B\u66F4\u65B0";
            model.actionHint = L"\u5F53\u524D\u8F93\u5165\u670D\u52A1\u7248\u672C\u4E0D\u517C\u5BB9\uFF0C\u8BF7\u7ACB\u5373\u66F4\u65B0\u670D\u52A1\u3002";
        }
        else if (model.uipiBlocked)
        {
            model.status = InputServiceStatus::UipiBlocked;
            model.canEnableOrStart = !model.isInstalled || !model.isRunning;
            model.canUpdate = compatUpdate;
            model.statusLabel = L"\u6743\u9650\u963B\u65AD (UIPI)";
            model.actionHint = L"\u524D\u53F0\u7A97\u53E3\u6743\u9650\u66F4\u9AD8\uFF0C\u8BF7\u542F\u7528\u7CFB\u7EDF\u8F93\u5165\u670D\u52A1\u6216\u63D0\u6743\u540E\u91CD\u8BD5\u3002";
        }
        else if (!model.isInstalled)
        {
            model.status = InputServiceStatus::NotInstalled;
            model.canEnableOrStart = true;
            model.statusLabel = L"\u672A\u5B89\u88C5";
            model.actionHint = L"\u542F\u7528\u7CFB\u7EDF\u8F93\u5165\u670D\u52A1\u540E\u53EF\u63A7\u5236\u7BA1\u7406\u5458\u7A97\u53E3\u4E0E UAC \u5F39\u7A97\u3002";
        }
        else if (!model.isRunning)
        {
            model.status = InputServiceStatus::InstalledStopped;
            model.canEnableOrStart = true;
            model.canUpdate = compatUpdate;
            model.statusLabel = L"\u5DF2\u5B89\u88C5\u672A\u8FD0\u884C";
            model.actionHint = L"\u8BF7\u542F\u52A8\u7CFB\u7EDF\u8F93\u5165\u670D\u52A1\u4EE5\u6062\u590D\u9AD8\u6743\u9650\u8F93\u5165\u3002";
        }
        else if (!model.isConnected)
        {
            model.status = InputServiceStatus::RunningDisconnected;
            model.canEnableOrStart = true;
            model.canUpdate = compatUpdate;
            model.statusLabel = L"\u8FD0\u884C\u4E2D\u672A\u8FDE\u63A5";
            model.actionHint = L"\u670D\u52A1\u8FDB\u7A0B\u5DF2\u542F\u52A8\u4F46\u672A\u5EFA\u7ACB IPC \u8FDE\u63A5\uFF0C\u8BF7\u5C1D\u8BD5\u91CD\u542F\u670D\u52A1\u3002";
        }
        else if (compatUpdate)
        {
            model.status = InputServiceStatus::UpdateAvailable;
            model.canUpdate = true;
            model.statusLabel = L"\u6709\u53EF\u7528\u66F4\u65B0";
            model.actionHint = L"\u5F53\u524D\u670D\u52A1\u53EF\u7528\uFF0C\u5EFA\u8BAE\u66F4\u65B0\u81F3\u6700\u65B0\u517C\u5BB9\u7248\u672C\u3002";
        }
        else
        {
            model.status = InputServiceStatus::Available;
            model.statusLabel = L"\u53EF\u7528";
            model.actionHint = L"\u7CFB\u7EDF\u8F93\u5165\u670D\u52A1\u8FD0\u884C\u6B63\u5E38\u3002";
        }
        return model;
    }

    // K07: 800ms triple independent Esc emergency reclaim guard (ignores auto-repeat).
    class EmergencyReclaimGuard
    {
    public:
        static constexpr int64_t kTripleEscWindowMs = 800;
        static constexpr size_t kRequiredPresses = 3;

        bool RecordEscapeKeyDown(int64_t timestampMs, bool isAutoRepeat) noexcept
        {
            if (isAutoRepeat) return false;
            if (count_ > 0 && timestampMs < timestamps_[count_ - 1])
            {
                Reset();
            }

            // Prune presses strictly older than kTripleEscWindowMs
            size_t keepStart = 0;
            while (keepStart < count_ && (timestampMs - timestamps_[keepStart]) > kTripleEscWindowMs)
            {
                ++keepStart;
            }
            if (keepStart > 0)
            {
                size_t const remaining = count_ - keepStart;
                for (size_t i = 0; i < remaining; ++i)
                {
                    timestamps_[i] = timestamps_[keepStart + i];
                }
                count_ = remaining;
            }

            if (count_ < kRequiredPresses)
            {
                timestamps_[count_++] = timestampMs;
            }
            else
            {
                timestamps_[0] = timestamps_[1];
                timestamps_[1] = timestamps_[2];
                timestamps_[2] = timestampMs;
            }

            if (count_ == kRequiredPresses && (timestamps_[kRequiredPresses - 1] - timestamps_[0]) <= kTripleEscWindowMs)
            {
                Reset();
                return true;
            }
            return false;
        }

        constexpr size_t PendingPressCount() const noexcept { return count_; }

        constexpr void Reset() noexcept
        {
            timestamps_ = {};
            count_ = 0;
        }

    private:
        std::array<int64_t, kRequiredPresses> timestamps_{};
        size_t count_{0};
    };

    // =========================================================================
    // C. M5 Clipboard Sync & File Transfer (C01-C04, F01-F08, File-01..07)
    // =========================================================================

    // C01: Single shared toggle governs both clipboard & file sharing (no split toggle).
    struct ClipboardSharePolicyState
    {
        bool sharedEnabled{true};
        bool peerConnected{false};
        bool canSyncNow{false};
        std::wstring scopeDescription;

        bool operator==(ClipboardSharePolicyState const&) const = default;
    };

    inline ClipboardSharePolicyState ProjectClipboardSharePolicy(TrayProtocol::Snapshot const& snap)
    {
        ClipboardSharePolicyState state{};
        state.sharedEnabled = snap.clipboardSyncEnabled;
        state.peerConnected = snap.peerControlConnected;
        state.canSyncNow = state.sharedEnabled && state.peerConnected;
        state.scopeDescription = L"\u5355\u4E00\u5F00\u5173\u540C\u65F6\u63A7\u5236\u526A\u8D34\u677F\u4E0E\u8DE8\u673A\u6587\u4EF6\u5171\u4EAB";
        return state;
    }

    // C03 / C04: Armed remote file index (ClearIndex never cancels in-flight transfers).
    struct ArmedFileIndexModel
    {
        bool isVisible{false};
        std::wstring peerHostId;
        int itemCount{0};
        bool hasDirectories{false};
        uint64_t knownBytes{0};
        std::wstring displayName;

        static ArmedFileIndexModel FromSnapshot(TrayProtocol::Snapshot const& snap)
        {
            ArmedFileIndexModel model{};
            model.peerHostId = Detail::Utf8BufferToWide(snap.peerHostId);
            model.itemCount = (std::max)(0, snap.remoteFileItemCount);
            model.hasDirectories = snap.remoteFileHasDirs;
            model.knownBytes = snap.remoteFileKnownBytes;
            model.displayName = UITransition::Text(snap.remoteFileName);
            model.isVisible = snap.remoteFileArmed && (model.itemCount > 0 || !model.displayName.empty());
            if (!model.isVisible)
            {
                model.itemCount = 0;
                model.hasDirectories = false;
                model.knownBytes = 0;
                model.displayName.clear();
            }
            return model;
        }

        // Clears only the armed file index; NEVER stops or modifies active transfers.
        bool ClearIndex() noexcept
        {
            bool const wasVisible = isVisible;
            isVisible = false;
            itemCount = 0;
            hasDirectories = false;
            knownBytes = 0;
            displayName.clear();
            return wasVisible;
        }

        bool operator==(ArmedFileIndexModel const&) const = default;
    };

    // F01 / F02: Paste receive directory & fallback explanation.
    struct PasteDirectoryModel
    {
        std::wstring currentDirectory;
        std::wstring defaultDirectory;
        bool isUsingFallbackDefault{false};
        std::wstring fallbackReason;

        bool ApplySelection(std::optional<std::wstring> const& pickedDirectory)
        {
            if (!pickedDirectory.has_value()) return false; // Cancel keeps previous directory.
            std::wstring_view const trimmed = Detail::TrimWide(*pickedDirectory);
            if (trimmed.empty()) return false;
            currentDirectory.assign(trimmed);
            isUsingFallbackDefault = false;
            fallbackReason.clear();
            return true;
        }

        void FallbackToDefault(std::wstring reason)
        {
            currentDirectory = defaultDirectory;
            isUsingFallbackDefault = true;
            fallbackReason = std::move(reason);
        }

        bool operator==(PasteDirectoryModel const&) const = default;
    };

    // F04-F08: Transfer queue, phase predicates, and host/generation anti-crosstalk guard.
    enum class TransferDirection : uint8_t
    {
        None = 0,
        Sending = 1,
        Receiving = 2
    };

    enum class TransferPhase : uint8_t
    {
        Idle = 0,
        Preparing,
        Running,
        Verifying,
        Completed,
        Failed,
        Cancelled,
        Paused
    };

    struct TransferTaskItem
    {
        uint32_t slotId{0};
        std::wstring peerHostId;
        uint64_t hostGeneration{0};
        TransferDirection direction{TransferDirection::None};
        TransferPhase phase{TransferPhase::Idle};
        int percent{0};
        uint64_t bytesDone{0};
        uint64_t totalBytes{0};
        int filesDone{0};
        int totalFiles{0};
        double bytesPerSec{0.0};
        int etaSeconds{-1};
        bool isDropFallback{false};
        std::wstring headline;
        std::wstring error;
        std::wstring firstPath;
        std::wstring destDir;

        constexpr bool IsActive() const noexcept
        {
            return phase == TransferPhase::Preparing ||
                   phase == TransferPhase::Running ||
                   phase == TransferPhase::Verifying;
        }

        constexpr bool IsTerminal() const noexcept
        {
            return phase == TransferPhase::Completed ||
                   phase == TransferPhase::Failed ||
                   phase == TransferPhase::Cancelled;
        }

        constexpr bool CanPause() const noexcept
        {
            return phase == TransferPhase::Running;
        }

        constexpr bool CanResume() const noexcept
        {
            return phase == TransferPhase::Paused;
        }

        constexpr bool CanCancel() const noexcept
        {
            return phase == TransferPhase::Preparing ||
                   phase == TransferPhase::Running ||
                   phase == TransferPhase::Verifying ||
                   phase == TransferPhase::Paused;
        }

        // Never allow reveal before full completion & flush/verification.
        bool CanRevealResult() const noexcept
        {
            return phase == TransferPhase::Completed && (!firstPath.empty() || !destDir.empty());
        }

        constexpr bool CanDismiss() const noexcept
        {
            return IsTerminal();
        }

        bool operator==(TransferTaskItem const&) const = default;
    };

    inline constexpr TransferDirection MapTransferDirection(int raw) noexcept
    {
        if (raw == 1) return TransferDirection::Sending;
        if (raw == 2) return TransferDirection::Receiving;
        return TransferDirection::None;
    }

    inline constexpr TransferPhase MapTransferPhase(TrayProtocol::TransferSlotItem const& slot) noexcept
    {
        switch (slot.phase)
        {
        case 0: return TransferPhase::Idle;
        case 1:
            if (!slot.manifestFinal && slot.totalBytes == 0u && slot.bytesDone == 0u)
            {
                return TransferPhase::Preparing;
            }
            if (slot.manifestFinal && slot.totalBytes > 0u && slot.bytesDone >= slot.totalBytes)
            {
                return TransferPhase::Verifying;
            }
            return TransferPhase::Running;
        case 2: return TransferPhase::Completed;
        case 3: return TransferPhase::Failed;
        case 4: return TransferPhase::Cancelled;
        case 5: return TransferPhase::Paused;
        default: return TransferPhase::Idle;
        }
    }

    inline std::vector<TransferTaskItem> ProjectTransferTasks(
        TrayProtocol::Snapshot const& snap,
        uint64_t hostGeneration = 1)
    {
        std::vector<TransferTaskItem> out;
        std::wstring const hostId = Detail::Utf8BufferToWide(snap.peerHostId);
        int const count = std::clamp(snap.transferCount, 0, TrayProtocol::MaxTransferSlots);
        out.reserve(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i)
        {
            auto const& slot = snap.transfers[i];
            if (slot.slotId == 0u && slot.phase == 0) continue;
            TransferTaskItem item{};
            item.slotId = slot.slotId;
            item.peerHostId = hostId;
            item.hostGeneration = hostGeneration;
            item.direction = MapTransferDirection(slot.direction);
            item.phase = MapTransferPhase(slot);
            item.percent = std::clamp(slot.percent, 0, 100);
            item.bytesDone = slot.bytesDone;
            item.totalBytes = slot.totalBytes;
            item.filesDone = (std::max)(0, slot.filesDone);
            item.totalFiles = (std::max)(0, slot.totalFiles);
            item.bytesPerSec = (slot.bytesPerSec > 0.0) ? slot.bytesPerSec : 0.0;
            item.etaSeconds = slot.etaSeconds;
            item.isDropFallback = slot.isDropFallback;
            item.headline = UITransition::Text(slot.headline);
            item.error = UITransition::Text(slot.error);
            item.firstPath = UITransition::Text(slot.firstPath);
            item.destDir = UITransition::Text(slot.destDir);
            out.push_back(std::move(item));
        }
        return out;
    }

    enum class TransferActionKind : uint8_t
    {
        Pause = 0,
        Resume,
        Cancel,
        RevealResult,
        Dismiss
    };

    enum class TransferActionCheck : uint8_t
    {
        Allowed = 0,
        RejectedInvalidSlot,
        RejectedHostChanged,
        RejectedSlotReused,
        RejectedTaskNotFound,
        RejectedPhaseNotAllowed
    };

    // Host-switch & slot-reuse anti-crosstalk guard.
    class TransferActionGuard
    {
    public:
        TransferActionGuard() = default;

        explicit TransferActionGuard(std::wstring initialPeerHostId, uint64_t initialGeneration = 1)
            : currentPeerHostId_(std::move(initialPeerHostId)),
              hostGeneration_(initialGeneration == 0u ? 1u : initialGeneration)
        {}

        bool OnActivePeerChanged(std::wstring_view newHostId)
        {
            if (newHostId == currentPeerHostId_) return false;
            currentPeerHostId_.assign(newHostId);
            ++hostGeneration_;
            return true;
        }

        std::wstring const& CurrentPeerHostId() const noexcept { return currentPeerHostId_; }
        uint64_t HostGeneration() const noexcept { return hostGeneration_; }

        TransferActionCheck Validate(
            TransferActionKind action,
            uint32_t slotId,
            std::wstring_view expectedPeerHostId,
            uint64_t expectedGeneration,
            std::vector<TransferTaskItem> const& tasks) const noexcept
        {
            if (slotId == 0u) return TransferActionCheck::RejectedInvalidSlot;

            bool const isPeerControlAction =
                (action == TransferActionKind::Pause ||
                 action == TransferActionKind::Resume ||
                 action == TransferActionKind::Cancel);

            if (isPeerControlAction &&
                (currentPeerHostId_.empty() ||
                 expectedGeneration != hostGeneration_ ||
                 expectedPeerHostId != currentPeerHostId_))
            {
                return TransferActionCheck::RejectedHostChanged;
            }

            TransferTaskItem const* matched = nullptr;
            for (auto const& task : tasks)
            {
                if (task.slotId == slotId)
                {
                    matched = &task;
                    break;
                }
            }
            if (!matched) return TransferActionCheck::RejectedTaskNotFound;

            if (matched->hostGeneration != expectedGeneration ||
                matched->peerHostId != expectedPeerHostId)
            {
                return TransferActionCheck::RejectedSlotReused;
            }

            bool phaseOk = false;
            switch (action)
            {
            case TransferActionKind::Pause:        phaseOk = matched->CanPause(); break;
            case TransferActionKind::Resume:       phaseOk = matched->CanResume(); break;
            case TransferActionKind::Cancel:       phaseOk = matched->CanCancel(); break;
            case TransferActionKind::RevealResult: phaseOk = matched->CanRevealResult(); break;
            case TransferActionKind::Dismiss:      phaseOk = matched->CanDismiss(); break;
            }
            return phaseOk ? TransferActionCheck::Allowed : TransferActionCheck::RejectedPhaseNotAllowed;
        }

    private:
        std::wstring currentPeerHostId_{};
        uint64_t hostGeneration_{1};
    };

    enum class TransferQueueState : uint8_t
    {
        Empty = 0,
        Active,
        PausedOnly,
        Finished
    };

    struct TransferQueueSummary
    {
        static constexpr size_t kDefaultCapsuleMaxRows = 3;

        TransferQueueState state{TransferQueueState::Empty};
        size_t totalCount{0};
        size_t activeCount{0};
        size_t pausedCount{0};
        size_t completedCount{0};
        size_t failedCount{0};
        size_t cancelledCount{0};
        size_t visibleCount{0};
        size_t overflowCount{0};
        std::vector<TransferTaskItem> visibleRows;

        bool ShowsOngoingTransfer() const noexcept
        {
            return state == TransferQueueState::Active;
        }

        // Closing the floating capsule window never cancels or pauses any transfer.
        static constexpr bool OnCapsuleWindowClosed() noexcept { return false; }

        bool operator==(TransferQueueSummary const&) const = default;
    };

    inline TransferQueueSummary BuildTransferQueueSummary(
        std::vector<TransferTaskItem> const& tasks,
        size_t maxRows = TransferQueueSummary::kDefaultCapsuleMaxRows)
    {
        TransferQueueSummary summary{};
        std::vector<TransferTaskItem> activeRows;
        std::vector<TransferTaskItem> pausedRows;
        std::vector<TransferTaskItem> finishedRows;

        for (auto const& task : tasks)
        {
            if (task.phase == TransferPhase::Idle) continue;
            ++summary.totalCount;
            if (task.IsActive())
            {
                ++summary.activeCount;
                activeRows.push_back(task);
            }
            else if (task.phase == TransferPhase::Paused)
            {
                ++summary.pausedCount;
                pausedRows.push_back(task);
            }
            else
            {
                if (task.phase == TransferPhase::Completed) ++summary.completedCount;
                else if (task.phase == TransferPhase::Failed) ++summary.failedCount;
                else if (task.phase == TransferPhase::Cancelled) ++summary.cancelledCount;
                finishedRows.push_back(task);
            }
        }

        if (summary.totalCount == 0u)
        {
            summary.state = TransferQueueState::Empty;
        }
        else if (summary.activeCount > 0u)
        {
            summary.state = TransferQueueState::Active;
        }
        else if (summary.pausedCount > 0u)
        {
            summary.state = TransferQueueState::PausedOnly;
        }
        else
        {
            summary.state = TransferQueueState::Finished;
        }

        auto appendSlice = [&](std::vector<TransferTaskItem> const& group) {
            for (auto const& item : group)
            {
                if (summary.visibleRows.size() >= maxRows) return;
                summary.visibleRows.push_back(item);
            }
        };
        appendSlice(activeRows);
        appendSlice(pausedRows);
        appendSlice(finishedRows);

        summary.visibleCount = summary.visibleRows.size();
        summary.overflowCount = (summary.totalCount > summary.visibleCount)
            ? (summary.totalCount - summary.visibleCount)
            : 0u;
        return summary;
    }
} // namespace UIP4LinkKvmTransfer
