#pragma once

// MiDisplay Peer Link Wire Contract v2 — 跨平台纯 C++20 协议层（零 Win32 依赖）。
// 包含：
// - UDP 发现 ("MDP1", v=2, 49527: beacon / discover / ping / pong)
// - TCP 握手前帧 ("MDH2", 49528/49529: probe_hello / probe_ack / client_hello / server_hello)
// - 握手后 12B 大端明文二进制帧头 + 原始载荷（无加密、无 GCM Tag）流式编解码
// - 统一消息类型枚举（含 0x03 PeerUnpairNotify 与 Phase 2/3/4 全量协议）
// - UnifiedWorkspaceLayout (0x11) 全局物理毫米多屏布局 & 向后兼容的 PeerLinkConfig 持久化
// - 自包含 SHA-256 / HMAC-SHA256 / RFC 8259 轻量化 JSON 编解码器

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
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

#include "BleProtocol.h"
#include "DisplayIdentify.h"

namespace PeerProtocol
{
    // —— 网络端口与协议常量 ——
    inline constexpr uint16_t kUdpDiscoveryPort = 49527;
    inline constexpr uint16_t kTcpControlPort = 49528;
    inline constexpr uint16_t kTcpBulkPort = 49529;
    inline constexpr uint16_t kUdpAudioMediaPort = 49530;
    inline constexpr int kProtocolVersion = 2;

    inline constexpr std::array<uint8_t, 4> kUdpMagic = { 'M', 'D', 'P', '1' };        // 0x4D 0x44 0x50 0x31
    inline constexpr std::array<uint8_t, 4> kHandshakeMagic = { 'M', 'D', 'H', '2' };  // 0x4D 0x44 0x48 0x32
    inline constexpr std::array<uint8_t, 4> kAudioMediaMagic = { 'M', 'D', 'A', '1' }; // 0x4D 0x44 0x41 0x31

    inline constexpr size_t kMaxUdpJsonBytes = 512;
    inline constexpr size_t kMaxUdpPacketBytes = 4 + kMaxUdpJsonBytes;
    inline constexpr uint32_t kMaxHandshakeJsonBytes = 16384;
    inline constexpr uint32_t kMaxFramePayloadBytes = 1048576; // 1 MiB
    inline constexpr size_t kFrameHeaderBytes = 12;
    inline constexpr size_t kGcmNonceBytes = 12;
    inline constexpr size_t kGcmTagBytes = 16;
    inline constexpr size_t kX963PublicKeyBytes = 65;
    inline constexpr size_t kRawSignatureBytes = 64;
    inline constexpr size_t kEccBlobHeaderBytes = 8;
    inline constexpr size_t kEccPublicBlobBytes = kEccBlobHeaderBytes + 64;  // 72B
    inline constexpr size_t kEccPrivateBlobBytes = kEccBlobHeaderBytes + 96; // 104B

    // Windows BCrypt P-256 公私钥 Blob Magic 常量（跨平台可单测）
    inline constexpr uint32_t kBcryptEcdhPublicP256Magic = 0x314B4345u;   // 'ECK1'
    inline constexpr uint32_t kBcryptEcdhPrivateP256Magic = 0x324B4345u;  // 'ECK2'
    inline constexpr uint32_t kBcryptEcdsaPublicP256Magic = 0x31534345u;  // 'ECS1'
    inline constexpr uint32_t kBcryptEcdsaPrivateP256Magic = 0x32534345u; // 'ECS2'

    inline constexpr uint64_t kBeaconIntervalMs = 2000;
    inline constexpr uint64_t kHeartbeatIntervalMs = 2000;
    inline constexpr uint64_t kHeartbeatTimeoutMs = 2500;
    inline constexpr uint64_t kResumeFallbackDialMs = 2500;
    inline constexpr uint64_t kPairingCodeTtlMs = 120000;
    inline constexpr uint64_t kDiscoveredHostTtlMs = 30000;
    inline constexpr uint64_t kPendingTrustTimeoutMs = 30000;
    inline constexpr uint64_t kOsLayoutSuppressionMs = 2500;
    inline constexpr uint64_t kWakeTopologyFreezeMs = 8000;
    inline constexpr uint64_t kSuspendTopologyFreezeMs = 12000;
    inline constexpr int kBulkSocketBufferBytes = 256 * 1024;

    // —— 统一消息类型注册表（Phase 2 + Phase 3/4 + Synergy v2）——
    enum class PeerMessageType : uint8_t
    {
        // Phase 2 / Synergy v2: 心跳、解绑通知、拓扑、全局物理布局同步、双向 DDC 中继
        HeartbeatPing = 0x01,
        HeartbeatPong = 0x02,
        PeerUnpairNotify = 0x03,
        TopologyHello = 0x10,
        SharedLayoutSync = 0x11,
        DdcRelayRequest = 0x12,
        DdcRelayAck = 0x13,
        CalibrationStateSync = 0x14,
        CalibrationCursorSync = 0x15,
        DisplayBrightnessStep = 0x16,
        DisplayBrightnessHud = 0x17,
        DisplayIdentify = 0x18,
        DisplayHandoff = 0x19,

        // Phase 3: 剪贴板、无限大小索引式文件/文件夹流式传输与跨设备拖拽（Control / Bulk）
        ClipboardText = 0x20,
        ClipboardBlobStart = 0x21,
        ClipboardBlobChunk = 0x22,
        ClipboardBlobEnd = 0x23,
        RemoteFileIndex = 0x24,
        FilePullRequest = 0x25,
        FileStreamManifest = 0x26,
        FileTreeEntry = 0x27,
        FileChunkData = 0x28,
        FileStreamEnd = 0x29,
        FileTransferControl = 0x2A,
        DragSessionSync = 0x2B,
        DragDropCommit = 0x2C,

        // Phase 4: Soft KVM 键鼠跨屏、USB HID 输入传输与对等微秒级时钟同步（v1/v2，严禁占用 0x40..0x46 音频协议号）
        KvmCrossEnter = 0x30,
        KvmCrossLeave = 0x31,
        KvmInputBatch = 0x32,
        KvmKeyUpSweep = 0x33,
        KvmControlSync = 0x34,
        KvmClockSync = 0x35,
        KvmEdgeGlow = 0x36, // Optional display hint. Never carries input or transfers focus.

        // Phase 5: 跨设备三栏音频混合器控制面
        AudioSessionHello = 0x40,
        AudioCatalogSync = 0x41,
        AudioMixerStateSync = 0x42,
        AudioTileMutation = 0x43,
        AudioGlobalVolumeStep = 0x44,
        AudioStreamSubscription = 0x45,
        AudioDiagnosticStats = 0x46,
    };

    enum class FrameDirection : uint8_t
    {
        ClientToServer = 0,
        ServerToClient = 1,
    };

    // =========================================================================
    // 1. 字节序、十六进制、常量时间比较与 BCrypt Blob 转换工具
    // =========================================================================

    inline constexpr uint16_t ReadBe16(uint8_t const* p) noexcept
    {
        return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
    }

    inline constexpr uint32_t ReadBe32(uint8_t const* p) noexcept
    {
        return (static_cast<uint32_t>(p[0]) << 24)
            | (static_cast<uint32_t>(p[1]) << 16)
            | (static_cast<uint32_t>(p[2]) << 8)
            | static_cast<uint32_t>(p[3]);
    }

    inline constexpr uint64_t ReadBe64(uint8_t const* p) noexcept
    {
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i)
        {
            v = (v << 8) | static_cast<uint64_t>(p[i]);
        }
        return v;
    }

    inline int64_t ReadBeInt64(uint8_t const* p) noexcept
    {
        uint64_t const u = ReadBe64(p);
        int64_t out = 0;
        std::memcpy(&out, &u, sizeof(out));
        return out;
    }

    inline constexpr uint32_t ReadLe32(uint8_t const* p) noexcept
    {
        return static_cast<uint32_t>(p[0])
            | (static_cast<uint32_t>(p[1]) << 8)
            | (static_cast<uint32_t>(p[2]) << 16)
            | (static_cast<uint32_t>(p[3]) << 24);
    }

    inline constexpr void WriteBe16(uint8_t* p, uint16_t v) noexcept
    {
        p[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        p[1] = static_cast<uint8_t>(v & 0xFFu);
    }

    inline constexpr void WriteBe32(uint8_t* p, uint32_t v) noexcept
    {
        p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        p[3] = static_cast<uint8_t>(v & 0xFFu);
    }

    inline constexpr void WriteBe64(uint8_t* p, uint64_t v) noexcept
    {
        for (int i = 0; i < 8; ++i)
        {
            p[i] = static_cast<uint8_t>((v >> (56 - i * 8)) & 0xFFu);
        }
    }

    inline void WriteBeInt64(uint8_t* p, int64_t v) noexcept
    {
        uint64_t u = 0;
        std::memcpy(&u, &v, sizeof(u));
        WriteBe64(p, u);
    }

    inline constexpr void WriteLe32(uint8_t* p, uint32_t v) noexcept
    {
        p[0] = static_cast<uint8_t>(v & 0xFFu);
        p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    }

    inline bool ConstantTimeEqual(uint8_t const* a, uint8_t const* b, size_t len) noexcept
    {
        uint8_t diff = 0;
        for (size_t i = 0; i < len; ++i)
        {
            diff |= static_cast<uint8_t>(a[i] ^ b[i]);
        }
        return diff == 0;
    }

    inline std::string BytesToHex(uint8_t const* data, size_t len)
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

    template <size_t N>
    inline std::string BytesToHex(std::array<uint8_t, N> const& data)
    {
        return BytesToHex(data.data(), N);
    }

    inline std::optional<std::vector<uint8_t>> HexToBytes(std::string_view hex)
    {
        if ((hex.size() & 1u) != 0)
        {
            return std::nullopt;
        }
        auto nibble = [](char ch) noexcept -> int {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
            if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
            return -1;
        };
        std::vector<uint8_t> out;
        out.reserve(hex.size() / 2);
        for (size_t i = 0; i < hex.size(); i += 2)
        {
            int hi = nibble(hex[i]);
            int lo = nibble(hex[i + 1]);
            if (hi < 0 || lo < 0)
            {
                return std::nullopt;
            }
            out.push_back(static_cast<uint8_t>((hi << 4) | lo));
        }
        return out;
    }

    template <size_t N>
    inline std::optional<std::array<uint8_t, N>> HexToFixedBytes(std::string_view hex)
    {
        if (hex.size() != N * 2)
        {
            return std::nullopt;
        }
        auto parsed = HexToBytes(hex);
        if (!parsed || parsed->size() != N)
        {
            return std::nullopt;
        }
        std::array<uint8_t, N> out{};
        std::memcpy(out.data(), parsed->data(), N);
        return out;
    }

    // CRITICAL Windows BCrypt 规则：
    // BCryptDeriveKey(hSecret, BCRYPT_KDF_RAW_SECRET, ...) 输出 32B 小端（逆序）X 坐标，
    // 必须整体翻转 32 字节才能得到标准大端 shared_x_be32（与 macOS CryptoKit 一致）。
    inline std::array<uint8_t, 32> Reverse32Bytes(std::array<uint8_t, 32> const& input) noexcept
    {
        std::array<uint8_t, 32> out{};
        for (size_t i = 0; i < 32; ++i)
        {
            out[i] = input[31 - i];
        }
        return out;
    }

    // BCRYPT_ECCKEY_BLOB ([4B Magic][4B cbKey=32][X_be 32B][Y_be 32B]) -> 65B ANSI X9.63 (0x04 || X || Y)
    inline std::optional<std::array<uint8_t, kX963PublicKeyBytes>> EccPublicBlobToX963(
        uint8_t const* blob,
        size_t len) noexcept
    {
        if (!blob || len < kEccPublicBlobBytes)
        {
            return std::nullopt;
        }
        uint32_t cbKey = ReadLe32(blob + 4);
        if (cbKey != 32u)
        {
            return std::nullopt;
        }
        std::array<uint8_t, kX963PublicKeyBytes> out{};
        out[0] = 0x04;
        std::memcpy(out.data() + 1, blob + kEccBlobHeaderBytes, 64);
        return out;
    }

    // 65B ANSI X9.63 (0x04 || X || Y) -> 72B BCRYPT_ECCKEY_BLOB
    inline std::optional<std::array<uint8_t, kEccPublicBlobBytes>> X963ToEccPublicBlob(
        std::array<uint8_t, kX963PublicKeyBytes> const& x963,
        uint32_t bcryptMagic) noexcept
    {
        if (x963[0] != 0x04)
        {
            return std::nullopt;
        }
        std::array<uint8_t, kEccPublicBlobBytes> blob{};
        WriteLe32(blob.data() + 0, bcryptMagic);
        WriteLe32(blob.data() + 4, 32u);
        std::memcpy(blob.data() + kEccBlobHeaderBytes, x963.data() + 1, 64);
        return blob;
    }

    // 65B ANSI X9.63 公钥 + 32B 大端私钥 d -> 104B BCRYPT_ECCPRIVATE_BLOB
    inline std::optional<std::array<uint8_t, kEccPrivateBlobBytes>> RawP256ToEccPrivateBlob(
        std::array<uint8_t, kX963PublicKeyBytes> const& x963Pub,
        std::array<uint8_t, 32> const& privD,
        uint32_t bcryptMagic) noexcept
    {
        if (x963Pub[0] != 0x04)
        {
            return std::nullopt;
        }
        std::array<uint8_t, kEccPrivateBlobBytes> blob{};
        WriteLe32(blob.data() + 0, bcryptMagic);
        WriteLe32(blob.data() + 4, 32u);
        std::memcpy(blob.data() + kEccBlobHeaderBytes, x963Pub.data() + 1, 64);
        std::memcpy(blob.data() + kEccBlobHeaderBytes + 64, privD.data(), 32);
        return blob;
    }

    // =========================================================================
    // 2. 自包含便携式 SHA-256 / HMAC-SHA256 / RFC 5869 HKDF-SHA256
    // =========================================================================

    namespace CryptoDetail
    {
        inline constexpr uint32_t Rotr32(uint32_t x, uint32_t n) noexcept
        {
            return (x >> n) | (x << (32u - n));
        }

        class Sha256Context
        {
        public:
            Sha256Context() noexcept { Reset(); }

            void Reset() noexcept
            {
                m_state = {
                    0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
                };
                m_bitLen = 0;
                m_bufLen = 0;
            }

            void Update(uint8_t const* data, size_t len) noexcept
            {
                if (!data || len == 0) return;
                size_t i = 0;
                if (m_bufLen > 0)
                {
                    while (i < len && m_bufLen < 64)
                    {
                        m_buf[m_bufLen++] = data[i++];
                    }
                    if (m_bufLen == 64)
                    {
                        Compress(m_buf.data());
                        m_bitLen += 512;
                        m_bufLen = 0;
                    }
                }
                while (i + 64 <= len)
                {
                    Compress(data + i);
                    m_bitLen += 512;
                    i += 64;
                }
                while (i < len)
                {
                    m_buf[m_bufLen++] = data[i++];
                }
            }

            void Update(std::string_view text) noexcept
            {
                Update(reinterpret_cast<uint8_t const*>(text.data()), text.size());
            }

            std::array<uint8_t, 32> Finalize() noexcept
            {
                uint64_t totalBits = m_bitLen + static_cast<uint64_t>(m_bufLen) * 8u;
                m_buf[m_bufLen++] = 0x80u;
                if (m_bufLen > 56)
                {
                    while (m_bufLen < 64) m_buf[m_bufLen++] = 0;
                    Compress(m_buf.data());
                    m_bufLen = 0;
                }
                while (m_bufLen < 56) m_buf[m_bufLen++] = 0;
                WriteBe64(m_buf.data() + 56, totalBits);
                Compress(m_buf.data());

                std::array<uint8_t, 32> digest{};
                for (size_t i = 0; i < 8; ++i)
                {
                    WriteBe32(digest.data() + i * 4, m_state[i]);
                }
                return digest;
            }

        private:
            void Compress(uint8_t const block[64]) noexcept
            {
                static constexpr std::array<uint32_t, 64> k = {
                    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
                    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
                    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
                    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
                    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
                    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
                    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
                    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
                };

                uint32_t w[64]{};
                for (size_t i = 0; i < 16; ++i)
                {
                    w[i] = ReadBe32(block + i * 4);
                }
                for (size_t i = 16; i < 64; ++i)
                {
                    uint32_t s0 = Rotr32(w[i - 15], 7) ^ Rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
                    uint32_t s1 = Rotr32(w[i - 2], 17) ^ Rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
                    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
                }

                uint32_t a = m_state[0], b = m_state[1], c = m_state[2], d = m_state[3];
                uint32_t e = m_state[4], f = m_state[5], g = m_state[6], h = m_state[7];

                for (size_t i = 0; i < 64; ++i)
                {
                    uint32_t S1 = Rotr32(e, 6) ^ Rotr32(e, 11) ^ Rotr32(e, 25);
                    uint32_t ch = (e & f) ^ ((~e) & g);
                    uint32_t temp1 = h + S1 + ch + k[i] + w[i];
                    uint32_t S0 = Rotr32(a, 2) ^ Rotr32(a, 13) ^ Rotr32(a, 22);
                    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
                    uint32_t temp2 = S0 + maj;

                    h = g; g = f; f = e; e = d + temp1;
                    d = c; c = b; b = a; a = temp1 + temp2;
                }

                m_state[0] += a; m_state[1] += b; m_state[2] += c; m_state[3] += d;
                m_state[4] += e; m_state[5] += f; m_state[6] += g; m_state[7] += h;
            }

            std::array<uint32_t, 8> m_state{};
            uint64_t m_bitLen{ 0 };
            std::array<uint8_t, 64> m_buf{};
            size_t m_bufLen{ 0 };
        };
    } // namespace CryptoDetail

    inline std::array<uint8_t, 32> Sha256(uint8_t const* data, size_t len) noexcept
    {
        CryptoDetail::Sha256Context ctx;
        ctx.Update(data, len);
        return ctx.Finalize();
    }

    inline std::array<uint8_t, 32> Sha256(std::string_view text) noexcept
    {
        return Sha256(reinterpret_cast<uint8_t const*>(text.data()), text.size());
    }

    inline std::array<uint8_t, 32> HmacSha256(
        uint8_t const* key,
        size_t keyLen,
        uint8_t const* msg,
        size_t msgLen) noexcept
    {
        std::array<uint8_t, 64> keyBlock{};
        if (keyLen > 64)
        {
            auto hashedKey = Sha256(key, keyLen);
            std::memcpy(keyBlock.data(), hashedKey.data(), 32);
        }
        else if (key && keyLen > 0)
        {
            std::memcpy(keyBlock.data(), key, keyLen);
        }

        std::array<uint8_t, 64> oPad{};
        std::array<uint8_t, 64> iPad{};
        for (size_t i = 0; i < 64; ++i)
        {
            oPad[i] = static_cast<uint8_t>(keyBlock[i] ^ 0x5Cu);
            iPad[i] = static_cast<uint8_t>(keyBlock[i] ^ 0x36u);
        }

        CryptoDetail::Sha256Context inner;
        inner.Update(iPad.data(), 64);
        inner.Update(msg, msgLen);
        auto innerDigest = inner.Finalize();

        CryptoDetail::Sha256Context outer;
        outer.Update(oPad.data(), 64);
        outer.Update(innerDigest.data(), 32);
        return outer.Finalize();
    }

    struct SessionKeys
    {
        std::array<uint8_t, 32> clientToServerKey{};
        std::array<uint8_t, 32> serverToClientKey{};
        std::array<uint8_t, 32> handshakeAuthKey{};

        std::array<uint8_t, 96> RawOkm96() const noexcept
        {
            std::array<uint8_t, 96> okm{};
            std::memcpy(okm.data() + 0, clientToServerKey.data(), 32);
            std::memcpy(okm.data() + 32, serverToClientKey.data(), 32);
            std::memcpy(okm.data() + 64, handshakeAuthKey.data(), 32);
            return okm;
        }
    };

    // RFC 5869 HKDF-SHA256 派生 96 字节 OKM（32B C2S Key + 32B S2C Key + 32B HandshakeAuthKey）
    inline SessionKeys DeriveSessionKeysHkdf(
        std::array<uint8_t, 32> const& salt,
        std::array<uint8_t, 32> const& sharedSecretBe32,
        std::string_view info)
    {
        auto prk = HmacSha256(salt.data(), salt.size(), sharedSecretBe32.data(), sharedSecretBe32.size());

        std::vector<uint8_t> buf;
        buf.reserve(32 + info.size() + 1);

        // T(1) = HMAC(PRK, info || 0x01)
        buf.assign(info.begin(), info.end());
        buf.push_back(0x01u);
        auto t1 = HmacSha256(prk.data(), prk.size(), buf.data(), buf.size());

        // T(2) = HMAC(PRK, T(1) || info || 0x02)
        buf.clear();
        buf.insert(buf.end(), t1.begin(), t1.end());
        buf.insert(buf.end(), info.begin(), info.end());
        buf.push_back(0x02u);
        auto t2 = HmacSha256(prk.data(), prk.size(), buf.data(), buf.size());

        // T(3) = HMAC(PRK, T(2) || info || 0x03)
        buf.clear();
        buf.insert(buf.end(), t2.begin(), t2.end());
        buf.insert(buf.end(), info.begin(), info.end());
        buf.push_back(0x03u);
        auto t3 = HmacSha256(prk.data(), prk.size(), buf.data(), buf.size());

        SessionKeys keys{};
        keys.clientToServerKey = t1;
        keys.serverToClientKey = t2;
        keys.handshakeAuthKey = t3;
        return keys;
    }

    inline std::array<uint8_t, 32> ComputePairSalt(std::string_view sixDigitCode)
    {
        std::string material = "MiDisplay-Pair-v1:";
        material.append(sixDigitCode);
        return Sha256(material);
    }

    inline std::string SessionInfoString(std::string_view channel)
    {
        std::string out = "MiDisplay-Session-v1:";
        out.append(channel);
        return out;
    }

    inline std::array<uint8_t, 32> ComputeTranscriptHash(
        std::array<uint8_t, kX963PublicKeyBytes> const& clientEphPub,
        std::array<uint8_t, kX963PublicKeyBytes> const& serverEphPub,
        std::array<uint8_t, kX963PublicKeyBytes> const& clientIdPub,
        std::array<uint8_t, kX963PublicKeyBytes> const& serverIdPub,
        std::array<uint8_t, 16> const& clientNonce,
        std::array<uint8_t, 16> const& serverNonce) noexcept
    {
        CryptoDetail::Sha256Context ctx;
        ctx.Update(clientEphPub.data(), clientEphPub.size());
        ctx.Update(serverEphPub.data(), serverEphPub.size());
        ctx.Update(clientIdPub.data(), clientIdPub.size());
        ctx.Update(serverIdPub.data(), serverIdPub.size());
        ctx.Update(clientNonce.data(), clientNonce.size());
        ctx.Update(serverNonce.data(), serverNonce.size());
        return ctx.Finalize();
    }

    inline std::array<uint8_t, 32> ComputeAuthTag(
        std::array<uint8_t, 32> const& handshakeAuthKey,
        std::string_view prefix,
        std::array<uint8_t, 32> const& transcriptHash)
    {
        std::vector<uint8_t> msg;
        msg.reserve(prefix.size() + 32);
        msg.insert(msg.end(), prefix.begin(), prefix.end());
        msg.insert(msg.end(), transcriptHash.begin(), transcriptHash.end());
        return HmacSha256(handshakeAuthKey.data(), handshakeAuthKey.size(), msg.data(), msg.size());
    }

    inline std::array<uint8_t, 32> ComputeServerAuthTag(
        std::array<uint8_t, 32> const& handshakeAuthKey,
        std::array<uint8_t, 32> const& transcriptHash)
    {
        return ComputeAuthTag(handshakeAuthKey, "server:", transcriptHash);
    }

    inline std::array<uint8_t, 32> ComputeClientAuthTag(
        std::array<uint8_t, 32> const& handshakeAuthKey,
        std::array<uint8_t, 32> const& transcriptHash)
    {
        return ComputeAuthTag(handshakeAuthKey, "client:", transcriptHash);
    }

    inline std::vector<uint8_t> BuildServerIdSignPayload(std::array<uint8_t, 32> const& transcriptHash)
    {
        static constexpr std::string_view kPrefix = "server-id:";
        std::vector<uint8_t> out;
        out.reserve(kPrefix.size() + 32);
        out.insert(out.end(), kPrefix.begin(), kPrefix.end());
        out.insert(out.end(), transcriptHash.begin(), transcriptHash.end());
        return out;
    }

    inline std::vector<uint8_t> BuildClientIdSignPayload(std::array<uint8_t, 32> const& transcriptHash)
    {
        static constexpr std::string_view kPrefix = "client-id:";
        std::vector<uint8_t> out;
        out.reserve(kPrefix.size() + 32);
        out.insert(out.end(), kPrefix.begin(), kPrefix.end());
        out.insert(out.end(), transcriptHash.begin(), transcriptHash.end());
        return out;
    }

    inline std::string ComputeIdentityFingerprint(std::array<uint8_t, kX963PublicKeyBytes> const& idPubX963)
    {
        auto digest = Sha256(idPubX963.data(), idPubX963.size());
        return BytesToHex(digest.data(), 8); // 16 位小写十六进制字符
    }

    // =========================================================================
    // 3. 握手前帧 ("MDH2") & 握手后 12B 大端明文二进制帧编解码
    // =========================================================================

    inline std::optional<std::vector<uint8_t>> EncodeHandshakeFrame(std::string_view jsonUtf8)
    {
        if (jsonUtf8.empty() || jsonUtf8.size() > kMaxHandshakeJsonBytes)
        {
            return std::nullopt;
        }
        std::vector<uint8_t> frame(8 + jsonUtf8.size());
        std::memcpy(frame.data(), kHandshakeMagic.data(), 4);
        WriteBe32(frame.data() + 4, static_cast<uint32_t>(jsonUtf8.size()));
        std::memcpy(frame.data() + 8, jsonUtf8.data(), jsonUtf8.size());
        return frame;
    }

    inline std::optional<uint32_t> DecodeHandshakeFrameLength(uint8_t const* header8, size_t len) noexcept
    {
        if (!header8 || len < 8)
        {
            return std::nullopt;
        }
        if (std::memcmp(header8, kHandshakeMagic.data(), 4) != 0)
        {
            return std::nullopt;
        }
        uint32_t payloadLen = ReadBe32(header8 + 4);
        if (payloadLen == 0 || payloadLen > kMaxHandshakeJsonBytes)
        {
            return std::nullopt;
        }
        return payloadLen;
    }

    inline std::optional<std::string> DecodeHandshakeFrame(
        uint8_t const* data,
        size_t len,
        size_t* outConsumed = nullptr)
    {
        auto jsonLen = DecodeHandshakeFrameLength(data, len);
        if (!jsonLen || len < 8u + static_cast<size_t>(*jsonLen))
        {
            return std::nullopt;
        }
        if (outConsumed)
        {
            *outConsumed = 8u + static_cast<size_t>(*jsonLen);
        }
        return std::string(reinterpret_cast<char const*>(data + 8), *jsonLen);
    }

    struct FrameHeader
    {
        uint32_t payloadLen{ 0 };
        PeerMessageType msgType{ PeerMessageType::HeartbeatPing };
        uint8_t flags{ 0 };
        uint16_t streamId{ 0 };
        uint32_t seqLow32{ 0 };

        bool operator==(FrameHeader const&) const = default;
    };

    inline std::array<uint8_t, kFrameHeaderBytes> EncodeFrameHeader(FrameHeader const& hdr) noexcept
    {
        std::array<uint8_t, kFrameHeaderBytes> raw{};
        WriteBe32(raw.data() + 0, hdr.payloadLen);
        raw[4] = static_cast<uint8_t>(hdr.msgType);
        raw[5] = hdr.flags;
        WriteBe16(raw.data() + 6, hdr.streamId);
        WriteBe32(raw.data() + 8, hdr.seqLow32);
        return raw;
    }

    inline std::optional<FrameHeader> DecodeFrameHeader(std::array<uint8_t, kFrameHeaderBytes> const& raw) noexcept
    {
        FrameHeader hdr{};
        hdr.payloadLen = ReadBe32(raw.data() + 0);
        if (hdr.payloadLen > kMaxFramePayloadBytes)
        {
            return std::nullopt;
        }
        hdr.msgType = static_cast<PeerMessageType>(raw[4]);
        hdr.flags = raw[5];
        hdr.streamId = ReadBe16(raw.data() + 6);
        hdr.seqLow32 = ReadBe32(raw.data() + 8);
        return hdr;
    }

    // Synergy v2 握手后 12B 大端帧头 + 原始明文载荷编码（无密文、无 16B GCM Tag）
    struct PlainFrame
    {
        FrameHeader header{};
        std::vector<uint8_t> payload;

        bool operator==(PlainFrame const&) const = default;
    };

    inline std::optional<std::vector<uint8_t>> EncodePlainFrame(
        PeerMessageType msgType,
        uint8_t const* payload,
        size_t payloadLen,
        uint16_t streamId = 0,
        uint32_t seqLow32 = 1,
        uint8_t flags = 0)
    {
        if (payloadLen > kMaxFramePayloadBytes || (payloadLen > 0 && !payload))
        {
            return std::nullopt;
        }
        FrameHeader hdr{};
        hdr.payloadLen = static_cast<uint32_t>(payloadLen);
        hdr.msgType = msgType;
        hdr.flags = flags;
        hdr.streamId = streamId;
        hdr.seqLow32 = seqLow32;
        auto hdrBytes = EncodeFrameHeader(hdr);

        std::vector<uint8_t> wire(kFrameHeaderBytes + payloadLen);
        std::memcpy(wire.data(), hdrBytes.data(), kFrameHeaderBytes);
        if (payloadLen > 0)
        {
            std::memcpy(wire.data() + kFrameHeaderBytes, payload, payloadLen);
        }
        return wire;
    }

    inline std::optional<PlainFrame> DecodePlainFrame(
        uint8_t const* data,
        size_t len,
        size_t* outConsumed = nullptr)
    {
        if (!data || len < kFrameHeaderBytes)
        {
            return std::nullopt;
        }
        std::array<uint8_t, kFrameHeaderBytes> hdrBytes{};
        std::memcpy(hdrBytes.data(), data, kFrameHeaderBytes);
        auto hdrOpt = DecodeFrameHeader(hdrBytes);
        if (!hdrOpt)
        {
            return std::nullopt;
        }
        size_t total = kFrameHeaderBytes + static_cast<size_t>(hdrOpt->payloadLen);
        if (len < total)
        {
            return std::nullopt;
        }
        PlainFrame frame{};
        frame.header = *hdrOpt;
        if (hdrOpt->payloadLen > 0)
        {
            frame.payload.assign(data + kFrameHeaderBytes, data + total);
        }
        if (outConsumed)
        {
            *outConsumed = total;
        }
        return frame;
    }

    // 增量流式明文二进制帧解码器（处理 TCP 粘包 / 半包）
    class PlainFrameStreamDecoder
    {
    public:
        // 喂入字节流并解析尽可能多的完整帧；返回 false 表示协议帧头非法（如 payloadLen > 1MiB）
        bool Feed(uint8_t const* data, size_t len, std::vector<PlainFrame>& outFrames)
        {
            if (data && len > 0)
            {
                m_buf.insert(m_buf.end(), data, data + len);
            }
            size_t offset = 0;
            while (m_buf.size() - offset >= kFrameHeaderBytes)
            {
                std::array<uint8_t, kFrameHeaderBytes> hdrBytes{};
                std::memcpy(hdrBytes.data(), m_buf.data() + offset, kFrameHeaderBytes);
                auto hdrOpt = DecodeFrameHeader(hdrBytes);
                if (!hdrOpt)
                {
                    m_buf.clear();
                    return false;
                }
                size_t total = kFrameHeaderBytes + static_cast<size_t>(hdrOpt->payloadLen);
                if (m_buf.size() - offset < total)
                {
                    break;
                }
                PlainFrame f{};
                f.header = *hdrOpt;
                if (hdrOpt->payloadLen > 0)
                {
                    f.payload.assign(m_buf.data() + offset + kFrameHeaderBytes, m_buf.data() + offset + total);
                }
                outFrames.push_back(std::move(f));
                offset += total;
            }
            if (offset > 0)
            {
                m_buf.erase(m_buf.begin(), m_buf.begin() + static_cast<ptrdiff_t>(offset));
            }
            return true;
        }

        size_t BufferedBytes() const noexcept { return m_buf.size(); }
        void Clear() { m_buf.clear(); }

    private:
        std::vector<uint8_t> m_buf;
    };

    inline std::array<uint8_t, kGcmNonceBytes> BuildGcmNonce(
        FrameDirection dir,
        uint64_t frameCounter) noexcept
    {
        std::array<uint8_t, kGcmNonceBytes> nonce{};
        if (dir == FrameDirection::ClientToServer)
        {
            nonce[0] = 'C'; nonce[1] = '2'; nonce[2] = 'S'; nonce[3] = '\0';
        }
        else
        {
            nonce[0] = 'S'; nonce[1] = '2'; nonce[2] = 'C'; nonce[3] = '\0';
        }
        WriteBe64(nonce.data() + 4, frameCounter);
        return nonce;
    }

    // 确定性发起者规则：hostId 字典序更小的一方主动拨号，超时 >= 2500ms 允许兜底拨号
    inline bool ShouldInitiateResume(
        std::string_view localHostId,
        std::string_view peerHostId,
        uint64_t elapsedSinceDiscoveredMs) noexcept
    {
        if (localHostId.empty() || peerHostId.empty() || localHostId == peerHostId)
        {
            return false;
        }
        if (localHostId < peerHostId)
        {
            return true;
        }
        return elapsedSinceDiscoveredMs >= kResumeFallbackDialMs;
    }

    // =========================================================================
    // 4. 轻量级 RFC 8259 JSON 编解码器（支持嵌套对象、数组、浮点、64位整数、UTF-8 转义）
    // =========================================================================

    namespace Json
    {
        struct Value;
        using Object = std::map<std::string, Value>;
        using Array = std::vector<Value>;

        struct Value
        {
            std::variant<std::nullptr_t, bool, int64_t, double, std::string, Array, Object> data{ nullptr };

            Value() = default;
            Value(std::nullptr_t) : data(nullptr) {}
            Value(bool v) : data(v) {}
            Value(int v) : data(static_cast<int64_t>(v)) {}
            Value(int64_t v) : data(v) {}
            Value(uint64_t v) : data(static_cast<int64_t>(v)) {}
            Value(double v) : data(v) {}
            Value(char const* v) : data(std::string(v ? v : "")) {}
            Value(std::string v) : data(std::move(v)) {}
            Value(Array v) : data(std::move(v)) {}
            Value(Object v) : data(std::move(v)) {}

            bool IsNull() const noexcept { return std::holds_alternative<std::nullptr_t>(data); }
            bool IsBool() const noexcept { return std::holds_alternative<bool>(data); }
            bool IsInt() const noexcept { return std::holds_alternative<int64_t>(data); }
            bool IsDouble() const noexcept { return std::holds_alternative<double>(data); }
            bool IsNumber() const noexcept { return IsInt() || IsDouble(); }
            bool IsString() const noexcept { return std::holds_alternative<std::string>(data); }
            bool IsArray() const noexcept { return std::holds_alternative<Array>(data); }
            bool IsObject() const noexcept { return std::holds_alternative<Object>(data); }

            bool AsBool(bool fallback = false) const noexcept
            {
                return IsBool() ? std::get<bool>(data) : fallback;
            }

            int64_t AsInt64(int64_t fallback = 0) const noexcept
            {
                if (IsInt()) return std::get<int64_t>(data);
                if (IsDouble()) return static_cast<int64_t>(std::llround(std::get<double>(data)));
                return fallback;
            }

            double AsDouble(double fallback = 0.0) const noexcept
            {
                if (IsDouble()) return std::get<double>(data);
                if (IsInt()) return static_cast<double>(std::get<int64_t>(data));
                return fallback;
            }

            std::string AsString(std::string_view fallback = {}) const
            {
                return IsString() ? std::get<std::string>(data) : std::string(fallback);
            }

            Array const* AsArray() const noexcept { return IsArray() ? &std::get<Array>(data) : nullptr; }
            Object const* AsObject() const noexcept { return IsObject() ? &std::get<Object>(data) : nullptr; }

            Value const* Get(std::string const& key) const noexcept
            {
                auto const* obj = AsObject();
                if (!obj) return nullptr;
                auto it = obj->find(key);
                return (it != obj->end()) ? &it->second : nullptr;
            }
        };

        inline void EscapeString(std::string_view s, std::string& out)
        {
            out.push_back('"');
            for (unsigned char ch : s)
            {
                switch (ch)
                {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (ch < 0x20u)
                    {
                        char buf[8]{};
                        std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                        out += buf;
                    }
                    else
                    {
                        out.push_back(static_cast<char>(ch));
                    }
                    break;
                }
            }
            out.push_back('"');
        }

        inline void StringifyImpl(Value const& v, std::string& out)
        {
            if (v.IsNull())
            {
                out += "null";
            }
            else if (v.IsBool())
            {
                out += v.AsBool() ? "true" : "false";
            }
            else if (v.IsInt())
            {
                out += std::to_string(std::get<int64_t>(v.data));
            }
            else if (v.IsDouble())
            {
                double d = std::get<double>(v.data);
                if (!std::isfinite(d))
                {
                    out += "0";
                }
                else
                {
                    char buf[64]{};
                    std::snprintf(buf, sizeof(buf), "%.6g", d);
                    out += buf;
                }
            }
            else if (v.IsString())
            {
                EscapeString(std::get<std::string>(v.data), out);
            }
            else if (auto const* arr = v.AsArray())
            {
                out.push_back('[');
                for (size_t i = 0; i < arr->size(); ++i)
                {
                    if (i > 0) out.push_back(',');
                    StringifyImpl((*arr)[i], out);
                }
                out.push_back(']');
            }
            else if (auto const* obj = v.AsObject())
            {
                out.push_back('{');
                bool first = true;
                for (auto const& [k, val] : *obj)
                {
                    if (!first) out.push_back(',');
                    first = false;
                    EscapeString(k, out);
                    out.push_back(':');
                    StringifyImpl(val, out);
                }
                out.push_back('}');
            }
        }

        inline std::string Stringify(Value const& v)
        {
            std::string out;
            out.reserve(128);
            StringifyImpl(v, out);
            return out;
        }

        class Parser
        {
        public:
            explicit Parser(std::string_view src, bool rejectDuplicateKeys = false) noexcept
                : m_src(src), m_rejectDuplicateKeys(rejectDuplicateKeys) {}

            std::optional<Value> Parse()
            {
                SkipWs();
                auto v = ParseValue(0);
                if (!v) return std::nullopt;
                SkipWs();
                if (m_pos != m_src.size()) return std::nullopt;
                return v;
            }

        private:
            static constexpr int kMaxDepth = 32;

            void SkipWs() noexcept
            {
                while (m_pos < m_src.size())
                {
                    char c = m_src[m_pos];
                    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++m_pos;
                    else break;
                }
            }

            std::optional<Value> ParseValue(int depth)
            {
                if (depth > kMaxDepth) return std::nullopt;
                SkipWs();
                if (m_pos >= m_src.size()) return std::nullopt;
                char c = m_src[m_pos];
                if (c == '{') return ParseObject(depth + 1);
                if (c == '[') return ParseArray(depth + 1);
                if (c == '"')
                {
                    auto s = ParseString();
                    if (!s) return std::nullopt;
                    return Value(std::move(*s));
                }
                if (c == 't')
                {
                    if (m_src.substr(m_pos, 4) == "true") { m_pos += 4; return Value(true); }
                    return std::nullopt;
                }
                if (c == 'f')
                {
                    if (m_src.substr(m_pos, 5) == "false") { m_pos += 5; return Value(false); }
                    return std::nullopt;
                }
                if (c == 'n')
                {
                    if (m_src.substr(m_pos, 4) == "null") { m_pos += 4; return Value(nullptr); }
                    return std::nullopt;
                }
                if (c == '-' || (c >= '0' && c <= '9'))
                {
                    return ParseNumber();
                }
                return std::nullopt;
            }

            std::optional<std::string> ParseString()
            {
                if (m_pos >= m_src.size() || m_src[m_pos] != '"') return std::nullopt;
                ++m_pos;
                std::string out;
                while (m_pos < m_src.size())
                {
                    char c = m_src[m_pos++];
                    if (c == '"') return out;
                    if (c == '\\')
                    {
                        if (m_pos >= m_src.size()) return std::nullopt;
                        char esc = m_src[m_pos++];
                        switch (esc)
                        {
                        case '"': out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/': out.push_back('/'); break;
                        case 'b': out.push_back('\b'); break;
                        case 'f': out.push_back('\f'); break;
                        case 'n': out.push_back('\n'); break;
                        case 'r': out.push_back('\r'); break;
                        case 't': out.push_back('\t'); break;
                        case 'u':
                        {
                            if (m_pos + 4 > m_src.size()) return std::nullopt;
                            uint32_t cp = 0;
                            for (int i = 0; i < 4; ++i)
                            {
                                char h = m_src[m_pos++];
                                int v = (h >= '0' && h <= '9') ? (h - '0')
                                    : (h >= 'a' && h <= 'f') ? (10 + h - 'a')
                                    : (h >= 'A' && h <= 'F') ? (10 + h - 'A') : -1;
                                if (v < 0) return std::nullopt;
                                cp = (cp << 4) | static_cast<uint32_t>(v);
                            }
                            // 处理 UTF-16 代理对
                            if (cp >= 0xD800u && cp <= 0xDBFFu && m_pos + 6 <= m_src.size()
                                && m_src[m_pos] == '\\' && m_src[m_pos + 1] == 'u')
                            {
                                uint32_t lo = 0;
                                bool ok = true;
                                for (int i = 0; i < 4; ++i)
                                {
                                    char h = m_src[m_pos + 2 + i];
                                    int v = (h >= '0' && h <= '9') ? (h - '0')
                                        : (h >= 'a' && h <= 'f') ? (10 + h - 'a')
                                        : (h >= 'A' && h <= 'F') ? (10 + h - 'A') : -1;
                                    if (v < 0) { ok = false; break; }
                                    lo = (lo << 4) | static_cast<uint32_t>(v);
                                }
                                if (ok && lo >= 0xDC00u && lo <= 0xDFFFu)
                                {
                                    m_pos += 6;
                                    cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                                }
                            }
                            AppendUtf8(out, cp);
                            break;
                        }
                        default:
                            return std::nullopt;
                        }
                    }
                    else
                    {
                        out.push_back(c);
                    }
                }
                return std::nullopt;
            }

            static void AppendUtf8(std::string& out, uint32_t cp)
            {
                if (cp < 0x80u)
                {
                    out.push_back(static_cast<char>(cp));
                }
                else if (cp < 0x800u)
                {
                    out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                }
                else if (cp < 0x10000u)
                {
                    out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                }
                else
                {
                    out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
                    out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
                    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                }
            }

            std::optional<Value> ParseNumber()
            {
                size_t start = m_pos;
                bool isFloat = false;
                if (m_pos < m_src.size() && m_src[m_pos] == '-') ++m_pos;
                if (m_pos >= m_src.size() || m_src[m_pos] < '0' || m_src[m_pos] > '9') return std::nullopt;
                // RFC 8259 disallows a leading zero followed by more integer digits.
                if (m_src[m_pos] == '0' && m_pos + 1 < m_src.size()
                    && m_src[m_pos + 1] >= '0' && m_src[m_pos + 1] <= '9') return std::nullopt;
                while (m_pos < m_src.size() && m_src[m_pos] >= '0' && m_src[m_pos] <= '9') ++m_pos;
                if (m_pos < m_src.size() && m_src[m_pos] == '.')
                {
                    isFloat = true;
                    ++m_pos;
                    if (m_pos >= m_src.size() || m_src[m_pos] < '0' || m_src[m_pos] > '9') return std::nullopt;
                    while (m_pos < m_src.size() && m_src[m_pos] >= '0' && m_src[m_pos] <= '9') ++m_pos;
                }
                if (m_pos < m_src.size() && (m_src[m_pos] == 'e' || m_src[m_pos] == 'E'))
                {
                    isFloat = true;
                    ++m_pos;
                    if (m_pos < m_src.size() && (m_src[m_pos] == '+' || m_src[m_pos] == '-')) ++m_pos;
                    if (m_pos >= m_src.size() || m_src[m_pos] < '0' || m_src[m_pos] > '9') return std::nullopt;
                    while (m_pos < m_src.size() && m_src[m_pos] >= '0' && m_src[m_pos] <= '9') ++m_pos;
                }
                std::string token(m_src.substr(start, m_pos - start));
                if (!isFloat)
                {
                    char* endPtr = nullptr;
                    long long val = std::strtoll(token.c_str(), &endPtr, 10);
                    if (endPtr == token.c_str() + token.size())
                    {
                        return Value(static_cast<int64_t>(val));
                    }
                }
                char* endPtr = nullptr;
                double d = std::strtod(token.c_str(), &endPtr);
                if (endPtr != token.c_str() + token.size() || !std::isfinite(d))
                {
                    return std::nullopt;
                }
                return Value(d);
            }

            std::optional<Value> ParseArray(int depth)
            {
                ++m_pos; // '['
                Array arr;
                SkipWs();
                if (m_pos < m_src.size() && m_src[m_pos] == ']')
                {
                    ++m_pos;
                    return Value(std::move(arr));
                }
                while (true)
                {
                    auto elem = ParseValue(depth);
                    if (!elem) return std::nullopt;
                    arr.push_back(std::move(*elem));
                    SkipWs();
                    if (m_pos >= m_src.size()) return std::nullopt;
                    if (m_src[m_pos] == ']') { ++m_pos; return Value(std::move(arr)); }
                    if (m_src[m_pos] != ',') return std::nullopt;
                    ++m_pos;
                }
            }

            std::optional<Value> ParseObject(int depth)
            {
                ++m_pos; // '{'
                Object obj;
                SkipWs();
                if (m_pos < m_src.size() && m_src[m_pos] == '}')
                {
                    ++m_pos;
                    return Value(std::move(obj));
                }
                while (true)
                {
                    SkipWs();
                    auto key = ParseString();
                    if (!key) return std::nullopt;
                    SkipWs();
                    if (m_pos >= m_src.size() || m_src[m_pos] != ':') return std::nullopt;
                    ++m_pos;
                    auto val = ParseValue(depth);
                    if (!val) return std::nullopt;
                    if (m_rejectDuplicateKeys && obj.contains(*key)) return std::nullopt;
                    obj[std::move(*key)] = std::move(*val);
                    SkipWs();
                    if (m_pos >= m_src.size()) return std::nullopt;
                    if (m_src[m_pos] == '}') { ++m_pos; return Value(std::move(obj)); }
                    if (m_src[m_pos] != ',') return std::nullopt;
                    ++m_pos;
                }
            }

            std::string_view m_src;
            bool m_rejectDuplicateKeys;
            size_t m_pos{ 0 };
        };

        inline std::optional<Value> Parse(std::string_view src)
        {
            return Parser(src).Parse();
        }
    } // namespace Json

    // =========================================================================
    // 5. 线缆数据结构与 JSON 编解码（100% 匹配 peer_synergy_v2_contract.md）
    // =========================================================================

    inline std::string NormalizeOsTag(std::string_view raw)
    {
        std::string lower;
        lower.reserve(raw.size());
        for (char c : raw)
        {
            if (c >= 'A' && c <= 'Z') lower.push_back(static_cast<char>(c - 'A' + 'a'));
            else lower.push_back(c);
        }
        if (lower == "macos" || lower == "mac" || lower == "darwin") return "macos";
        if (lower == "windows" || lower == "win" || lower == "win32") return "windows";
        return lower;
    }

    struct PeerBeaconPacket
    {
        int v{ kProtocolVersion };
        std::string kind{ "beacon" }; // "beacon" | "discover"
        std::string hostId;
        std::string hostName;
        std::string os{ "windows" };
        uint16_t ctrlPort{ kTcpControlPort };
        uint16_t bulkPort{ kTcpBulkPort };
        bool isLinkLocal{ false };
        bool isWiredHint{ false };
        int64_t tsMs{ 0 };

        bool operator==(PeerBeaconPacket const&) const = default;
    };

    struct PeerRttProbePacket
    {
        int v{ kProtocolVersion };
        std::string kind{ "ping" }; // "ping" or "pong"
        std::string hostId;
        uint64_t seq{ 0 };
        int64_t sentUs{ 0 };

        bool operator==(PeerRttProbePacket const&) const = default;
    };

    inline std::vector<uint8_t> EncodeUdpBeaconPacket(PeerBeaconPacket const& pkt)
    {
        Json::Object obj;
        obj["v"] = pkt.v;
        obj["kind"] = (pkt.kind == "discover") ? std::string("discover") : std::string("beacon");
        obj["hostId"] = pkt.hostId;
        obj["hostName"] = pkt.hostName;
        obj["os"] = NormalizeOsTag(pkt.os);
        obj["ctrlPort"] = static_cast<int64_t>(pkt.ctrlPort);
        obj["bulkPort"] = static_cast<int64_t>(pkt.bulkPort);
        obj["isLinkLocal"] = pkt.isLinkLocal;
        obj["isWiredHint"] = pkt.isWiredHint;
        obj["tsMs"] = pkt.tsMs;
        std::string json = Json::Stringify(Json::Value(std::move(obj)));
        std::vector<uint8_t> raw(4 + json.size());
        std::memcpy(raw.data(), kUdpMagic.data(), 4);
        std::memcpy(raw.data() + 4, json.data(), json.size());
        return raw;
    }

    inline std::vector<uint8_t> EncodeUdpRttProbePacket(PeerRttProbePacket const& pkt)
    {
        Json::Object obj;
        obj["v"] = pkt.v;
        obj["kind"] = pkt.kind;
        obj["hostId"] = pkt.hostId;
        obj["seq"] = static_cast<int64_t>(pkt.seq);
        obj["sentUs"] = pkt.sentUs;
        std::string json = Json::Stringify(Json::Value(std::move(obj)));
        std::vector<uint8_t> raw(4 + json.size());
        std::memcpy(raw.data(), kUdpMagic.data(), 4);
        std::memcpy(raw.data() + 4, json.data(), json.size());
        return raw;
    }

    inline std::optional<Json::Value> DecodeUdpMagicJson(uint8_t const* data, size_t len)
    {
        if (!data || len <= 4 || len > kMaxUdpPacketBytes)
        {
            return std::nullopt;
        }
        if (std::memcmp(data, kUdpMagic.data(), 4) != 0)
        {
            return std::nullopt;
        }
        return Json::Parse(std::string_view(reinterpret_cast<char const*>(data + 4), len - 4));
    }

    inline std::optional<PeerBeaconPacket> ParseUdpBeaconPacket(Json::Value const& val)
    {
        if (!val.IsObject()) return std::nullopt;
        auto const* kindVal = val.Get("kind");
        if (!kindVal) return std::nullopt;
        std::string kind = kindVal->AsString();
        if (kind != "beacon" && kind != "discover") return std::nullopt;
        PeerBeaconPacket out{};
        if (auto const* p = val.Get("v")) out.v = static_cast<int>(p->AsInt64(kProtocolVersion));
        out.kind = std::move(kind);
        if (auto const* p = val.Get("hostId")) out.hostId = p->AsString();
        if (auto const* p = val.Get("hostName")) out.hostName = p->AsString();
        if (auto const* p = val.Get("os")) out.os = NormalizeOsTag(p->AsString());
        if (auto const* p = val.Get("ctrlPort")) out.ctrlPort = static_cast<uint16_t>(p->AsInt64(kTcpControlPort));
        if (auto const* p = val.Get("bulkPort")) out.bulkPort = static_cast<uint16_t>(p->AsInt64(kTcpBulkPort));
        if (auto const* p = val.Get("isLinkLocal")) out.isLinkLocal = p->AsBool();
        if (auto const* p = val.Get("isWiredHint")) out.isWiredHint = p->AsBool();
        if (auto const* p = val.Get("tsMs")) out.tsMs = p->AsInt64();
        if (out.hostId.empty()) return std::nullopt;
        return out;
    }

    inline std::optional<PeerRttProbePacket> ParseUdpRttProbePacket(Json::Value const& val)
    {
        if (!val.IsObject()) return std::nullopt;
        auto const* kindVal = val.Get("kind");
        if (!kindVal) return std::nullopt;
        std::string kind = kindVal->AsString();
        if (kind != "ping" && kind != "pong") return std::nullopt;
        PeerRttProbePacket out{};
        if (auto const* p = val.Get("v")) out.v = static_cast<int>(p->AsInt64(kProtocolVersion));
        out.kind = std::move(kind);
        if (auto const* p = val.Get("hostId")) out.hostId = p->AsString();
        if (auto const* p = val.Get("seq")) out.seq = static_cast<uint64_t>(p->AsInt64());
        if (auto const* p = val.Get("sentUs")) out.sentUs = p->AsInt64();
        if (out.hostId.empty()) return std::nullopt;
        return out;
    }

    // —— TCP "MDH2" 主动探测与零配对码握手消息（Section 1.2 & 2.2）——

    struct ProbeHelloPacket
    {
        std::string type{ "probe_hello" };
        int v{ kProtocolVersion };
        std::string hostId;
        std::string hostName;
        std::string os{ "windows" };
        uint16_t ctrlPort{ kTcpControlPort };
        uint16_t bulkPort{ kTcpBulkPort };
        int64_t tsMs{ 0 };

        bool operator==(ProbeHelloPacket const&) const = default;
    };

    struct ProbeAckPacket
    {
        std::string type{ "probe_ack" };
        int v{ kProtocolVersion };
        bool ok{ true };
        std::string hostId;
        std::string hostName;
        std::string os{ "windows" };
        uint16_t ctrlPort{ kTcpControlPort };
        uint16_t bulkPort{ kTcpBulkPort };
        int64_t tsMs{ 0 };

        bool operator==(ProbeAckPacket const&) const = default;
    };

    struct ClientHelloPacket
    {
        std::string type{ "client_hello" };
        int v{ kProtocolVersion };
        std::string channel{ "control" }; // "control" | "bulk"
        std::string hostId;
        std::string hostName;
        std::string os{ "windows" };
        int64_t clientTsMs{ 0 };

        bool operator==(ClientHelloPacket const&) const = default;
    };

    struct ServerHelloPacket
    {
        std::string type{ "server_hello" };
        int v{ kProtocolVersion };
        bool ok{ false };
        std::string error;
        std::string hostId;
        std::string hostName;
        std::string os{ "windows" };
        int64_t clientTsEchoMs{ 0 };
        int64_t serverTsMs{ 0 };

        bool operator==(ServerHelloPacket const&) const = default;
    };

    struct PeerUnpairNotifyPacket
    {
        std::string hostId;

        bool operator==(PeerUnpairNotifyPacket const&) const = default;
    };

    inline std::string SerializeProbeHello(ProbeHelloPacket const& pkt)
    {
        Json::Object obj;
        obj["type"] = "probe_hello";
        obj["v"] = pkt.v;
        obj["hostId"] = pkt.hostId;
        obj["hostName"] = pkt.hostName;
        obj["os"] = NormalizeOsTag(pkt.os);
        obj["ctrlPort"] = static_cast<int64_t>(pkt.ctrlPort);
        obj["bulkPort"] = static_cast<int64_t>(pkt.bulkPort);
        obj["tsMs"] = pkt.tsMs;
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::optional<ProbeHelloPacket> ParseProbeHello(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        if (auto const* t = root->Get("type"); !t || t->AsString() != "probe_hello") return std::nullopt;
        ProbeHelloPacket out{};
        if (auto const* p = root->Get("v")) out.v = static_cast<int>(p->AsInt64(kProtocolVersion));
        if (auto const* p = root->Get("hostId")) out.hostId = p->AsString();
        if (auto const* p = root->Get("hostName")) out.hostName = p->AsString();
        if (auto const* p = root->Get("os")) out.os = NormalizeOsTag(p->AsString());
        if (auto const* p = root->Get("ctrlPort")) out.ctrlPort = static_cast<uint16_t>(p->AsInt64(kTcpControlPort));
        if (auto const* p = root->Get("bulkPort")) out.bulkPort = static_cast<uint16_t>(p->AsInt64(kTcpBulkPort));
        if (auto const* p = root->Get("tsMs")) out.tsMs = p->AsInt64();
        if (out.hostId.empty()) return std::nullopt;
        return out;
    }

    inline std::string SerializeProbeAck(ProbeAckPacket const& pkt)
    {
        Json::Object obj;
        obj["type"] = "probe_ack";
        obj["v"] = pkt.v;
        obj["ok"] = pkt.ok;
        obj["hostId"] = pkt.hostId;
        obj["hostName"] = pkt.hostName;
        obj["os"] = NormalizeOsTag(pkt.os);
        obj["ctrlPort"] = static_cast<int64_t>(pkt.ctrlPort);
        obj["bulkPort"] = static_cast<int64_t>(pkt.bulkPort);
        obj["tsMs"] = pkt.tsMs;
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::optional<ProbeAckPacket> ParseProbeAck(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        if (auto const* t = root->Get("type"); !t || t->AsString() != "probe_ack") return std::nullopt;
        ProbeAckPacket out{};
        if (auto const* p = root->Get("v")) out.v = static_cast<int>(p->AsInt64(kProtocolVersion));
        if (auto const* p = root->Get("ok")) out.ok = p->AsBool(false);
        if (auto const* p = root->Get("hostId")) out.hostId = p->AsString();
        if (auto const* p = root->Get("hostName")) out.hostName = p->AsString();
        if (auto const* p = root->Get("os")) out.os = NormalizeOsTag(p->AsString());
        if (auto const* p = root->Get("ctrlPort")) out.ctrlPort = static_cast<uint16_t>(p->AsInt64(kTcpControlPort));
        if (auto const* p = root->Get("bulkPort")) out.bulkPort = static_cast<uint16_t>(p->AsInt64(kTcpBulkPort));
        if (auto const* p = root->Get("tsMs")) out.tsMs = p->AsInt64();
        if (out.hostId.empty()) return std::nullopt;
        return out;
    }

    inline std::string SerializeClientHello(ClientHelloPacket const& pkt)
    {
        Json::Object obj;
        obj["type"] = "client_hello";
        obj["v"] = pkt.v;
        obj["channel"] = pkt.channel;
        obj["hostId"] = pkt.hostId;
        obj["hostName"] = pkt.hostName;
        obj["os"] = NormalizeOsTag(pkt.os);
        obj["clientTsMs"] = pkt.clientTsMs;
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::optional<ClientHelloPacket> ParseClientHello(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        if (auto const* t = root->Get("type"); !t || t->AsString() != "client_hello") return std::nullopt;
        ClientHelloPacket out{};
        if (auto const* p = root->Get("v")) out.v = static_cast<int>(p->AsInt64(kProtocolVersion));
        if (auto const* p = root->Get("channel")) out.channel = p->AsString("control");
        if (auto const* p = root->Get("hostId")) out.hostId = p->AsString();
        if (auto const* p = root->Get("hostName")) out.hostName = p->AsString();
        if (auto const* p = root->Get("os")) out.os = NormalizeOsTag(p->AsString());
        if (auto const* p = root->Get("clientTsMs")) out.clientTsMs = p->AsInt64();
        if (out.hostId.empty()) return std::nullopt;
        if (out.channel != "control" && out.channel != "bulk") return std::nullopt;
        return out;
    }

    inline std::string SerializeServerHello(ServerHelloPacket const& pkt)
    {
        Json::Object obj;
        obj["type"] = "server_hello";
        obj["v"] = pkt.v;
        obj["ok"] = pkt.ok;
        if (pkt.ok)
        {
            obj["error"] = nullptr;
        }
        else
        {
            obj["error"] = pkt.error.empty() ? std::string("rejected") : pkt.error;
        }
        obj["hostId"] = pkt.hostId;
        obj["hostName"] = pkt.hostName;
        obj["os"] = NormalizeOsTag(pkt.os);
        obj["clientTsEchoMs"] = pkt.clientTsEchoMs;
        obj["serverTsMs"] = pkt.serverTsMs;
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::optional<ServerHelloPacket> ParseServerHello(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        if (auto const* t = root->Get("type"); !t || t->AsString() != "server_hello") return std::nullopt;
        ServerHelloPacket out{};
        if (auto const* p = root->Get("v")) out.v = static_cast<int>(p->AsInt64(kProtocolVersion));
        if (auto const* p = root->Get("ok")) out.ok = p->AsBool();
        if (auto const* p = root->Get("error"); p && !p->IsNull()) out.error = p->AsString();
        if (auto const* p = root->Get("hostId")) out.hostId = p->AsString();
        if (auto const* p = root->Get("hostName")) out.hostName = p->AsString();
        if (auto const* p = root->Get("os")) out.os = NormalizeOsTag(p->AsString());
        if (auto const* p = root->Get("clientTsEchoMs")) out.clientTsEchoMs = p->AsInt64();
        if (auto const* p = root->Get("serverTsMs")) out.serverTsMs = p->AsInt64();
        if (out.ok && out.hostId.empty()) return std::nullopt;
        return out;
    }

    inline std::string SerializePeerUnpairNotify(PeerUnpairNotifyPacket const& pkt)
    {
        Json::Object obj;
        obj["hostId"] = pkt.hostId;
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::optional<PeerUnpairNotifyPacket> ParsePeerUnpairNotify(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        PeerUnpairNotifyPacket out{};
        if (auto const* p = root->Get("hostId")) out.hostId = p->AsString();
        return out;
    }

    // —— Section 3.1: TopologyHello (0x10) ——

    struct PeerDisplayDescriptor
    {
        std::string displayKey;
        std::string name;
        std::string pnpId;
        uint32_t serialNumber{ 0 };
        double boundsX{ 0.0 };
        double boundsY{ 0.0 };
        double boundsW{ 0.0 };
        double boundsH{ 0.0 };
        int pixelWidth{ 0 };
        int pixelHeight{ 0 };
        double scaleFactor{ 1.0 };
        int rotationDegrees{ 0 };
        double orientedWidthMm{ 0.0 };
        double orientedHeightMm{ 0.0 };
        bool isActive{ true };
        bool isBuiltin{ false };
        bool isPrimary{ false };
        bool isSmartMonitor{ false };
        bool supportsDdcInput{ false };
        int anchoredVcp60{ 0 }; // 0 表示未锚定
        std::string smartMonitorId; // 可选：归一化 8 位大写 hex 蓝牙短 ID（如 "EA46C887"），缺失/非智能屏为空（置于末尾保持聚合初始化兼容）
        int manufactureWeek{ 0 }; // 可选：EDID 出厂周 1..54（0 表示未知）
        int manufactureYear{ 0 }; // 可选：EDID 出厂年 1990..2245（0 表示未知）
        std::string transportFamily; // 可选："hdmi" | "dp" | ""
        int refreshRateHz{ 0 }; // 可选：刷新率 Hz（0 表示未知）
        int brightnessPercent{ -1 }; // 可选：当前亮度百分比 0..100（-1 表示未知，仅 0..100 时序列化）

        bool operator==(PeerDisplayDescriptor const&) const = default;
    };

    inline std::string NormalizeDisplayTransportFamily(std::string_view raw)
    {
        auto trimmed = BleProtocol::Detail::TrimAscii(raw);
        std::string lower;
        lower.reserve(trimmed.size());
        for (char ch : trimmed)
        {
            lower.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch);
        }
        if (lower == "hdmi") return "hdmi";
        if (lower == "dp" || lower == "displayport") return "dp";
        return {};
    }

    // 带内交换的物理网卡端点（跨平台共享线协议契约，与 macOS 端字节一致）
    struct PeerAdvertisedEndpoint
    {
        std::string ip;          // 裸 IP，不含 "%scope"
        std::string family;      // "ipv4" | "ipv6"
        std::string transport;   // "wired" | "wifi" | "unknown"
        bool isLinkLocal{ false }; // fe80::/10 或 169.254.0.0/16
        uint16_t ctrlPort{ kTcpControlPort };
        uint16_t bulkPort{ kTcpBulkPort };

        bool operator==(PeerAdvertisedEndpoint const&) const = default;
    };

    struct PeerSmartPortClaim
    {
        std::string smartMonitorId; // 归一化 8 位大写 hex（如 "877EEAAF"）
        int port{ 0 };              // 合法物理输入源：23 / 24 / 29 / 30
        std::string hostOs;         // "mac" | "win"
        bool softDisconnected{ false };

        bool operator==(PeerSmartPortClaim const&) const = default;
    };

    // JSON numbers shared by both desktop clients must be exact integers.
    inline constexpr uint64_t kMaxClipboardClock = (1ULL << 53) - 1;
    inline constexpr uint64_t kMaxClipboardClockId = kMaxClipboardClock;

    inline std::optional<uint64_t> ParseClipboardClockValue(Json::Value const* value) noexcept
    {
        if (!value || !value->IsInt()) return std::nullopt;
        auto raw = value->AsInt64();
        if (raw < 0 || static_cast<uint64_t>(raw) > kMaxClipboardClock) return std::nullopt;
        return static_cast<uint64_t>(raw);
    }

    // One versioned value per pair. A missing stamp means the user has never
    // adjusted the slider; never let an implicit 1.00 overwrite a real edit.
    struct CrossMouseSpeed
    {
        uint32_t percent{ 100 };
        int64_t updatedAtMs{};
        std::string updatedBy;
        bool operator==(CrossMouseSpeed const&) const = default;

        bool IsValid() const noexcept
        {
            return percent >= 25 && percent <= 200 && updatedAtMs > 0
                && updatedAtMs < 9007199254740991LL && !updatedBy.empty() && updatedBy.size() <= 128;
        }

        bool ShouldReplace(CrossMouseSpeed const& current, std::string_view local, std::string_view peer) const noexcept
        {
            return IsValid() && !local.empty() && !peer.empty() && (updatedBy == local || updatedBy == peer)
                && (updatedAtMs > current.updatedAtMs || (updatedAtMs == current.updatedAtMs && updatedBy > current.updatedBy));
        }
    };

    inline void AddCrossMouseSpeed(Json::Object& obj, CrossMouseSpeed const& speed)
    {
        if (!speed.IsValid()) return;
        obj["crossMouseSpeedScale"] = speed.percent / 100.0;
        obj["crossMouseSpeedUpdatedAtMs"] = speed.updatedAtMs;
        obj["crossMouseSpeedUpdatedBy"] = speed.updatedBy;
    }

    inline std::optional<CrossMouseSpeed> ParseCrossMouseSpeed(Json::Value const& obj)
    {
        auto const* scale = obj.Get("crossMouseSpeedScale");
        auto const* stamp = obj.Get("crossMouseSpeedUpdatedAtMs");
        auto const* author = obj.Get("crossMouseSpeedUpdatedBy");
        if (!scale || !scale->IsNumber() || !stamp || !stamp->IsInt() || !author) return std::nullopt;
        double const value = scale->AsDouble();
        if (!std::isfinite(value) || value < 0.25 || value > 2.0) return std::nullopt;
        CrossMouseSpeed speed{ static_cast<uint32_t>(std::lround(value * 100.0)), stamp->AsInt64(), author->AsString() };
        if (!speed.IsValid()) return std::nullopt;
        return speed;
    }

    // Nominal Windows pointer gain with acceleration disabled. This is a
    // reference marker only, independent of the actual injection multiplier.
    inline std::optional<double> WindowsMouseSpeedScale(uint32_t speed) noexcept
    {
        constexpr double gains[]{ 1.0 / 32, 1.0 / 16, 0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875, 1.0,
            1.25, 1.5, 1.75, 2.0, 2.25, 2.5, 2.75, 3.0, 3.25, 3.5 };
        if (speed < 1 || speed > 20) return std::nullopt;
        return gains[speed - 1];
    }

    inline std::optional<uint32_t> MouseSpeedMarker(std::optional<double> scale) noexcept
    {
        if (!scale || !std::isfinite(*scale) || *scale <= 0.0) return std::nullopt;
        return static_cast<uint32_t>(std::lround(std::clamp(*scale, 0.25, 2.0) * 100.0));
    }

    struct PeerHostTopology
    {
        std::string hostId;
        std::string hostName;
        std::string os{ "windows" };
        int activeDisplayCount{ 0 };
        std::vector<PeerDisplayDescriptor> displays;
        // 向后兼容扩展：本机当前控制 socket 的连接介质 "wired" | "wifi" | "unknown"（空串=旧版未上报）
        std::string localTransport;
        // 当前控制 socket 是否为 169.254.0.0/16 Link-Local 直连（缺失=false）
        bool localLinkLocal{ false };
        // 向后兼容扩展：本机活跃物理网卡端点列表（有线优先、IPv6 fe80:: 在前；缺失=旧版未上报）
        std::vector<PeerAdvertisedEndpoint> advertisedEndpoints;
        // 向后兼容扩展：本机物理连接/软断开的智能显示器端口认领声明（缺失=旧版未上报）
        std::vector<PeerSmartPortClaim> smartPortClaims;

        uint64_t clipboardClock{ 0 }; // optional high-water mark, never carries clipboard data
        bool hasClipboardClock{ false }; // distinguish explicit zero from a missing/invalid field
        uint64_t clipboardClockRequest{ 0 }; // 0 = absent, echo only as clipboardClockReply
        uint64_t clipboardClockReply{ 0 };
        bool supportsDisplayIdentify{ false };
        bool supportsDisplayHandoff{ false };
        bool supportsRebuildProxy{ false };
        bool rawUnscaledMouseDeltaSupported{ false };
        std::optional<double> systemMouseSpeedScale;
        std::optional<CrossMouseSpeed> crossMouseSpeed;
        bool operator==(PeerHostTopology const&) const = default;
    };

    // 归一化端口认领 OS 标签：仅允许 "mac" / "win"（大小写不敏感，兼容 "macos" / "windows"，其它值返回空串）
    inline std::string NormalizePortClaimHostOs(std::string_view raw)
    {
        auto trimmed = BleProtocol::Detail::TrimAscii(raw);
        std::string lower;
        lower.reserve(trimmed.size());
        for (char ch : trimmed)
        {
            lower.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch);
        }
        if (lower == "mac" || lower == "macos") return "mac";
        if (lower == "win" || lower == "windows") return "win";
        return {};
    }

    // 生成确定性、合法的对端合成 PortHost ID（"PEER_" + 至多 11 位大写字母数字，无字母数字则 "PEER_LINK"），
    // 保证长度在 [9, 16]、通过 BleProtocol::IsValidHostId 且永不与本机 8 位 Hex HostId 冲突。
    inline std::string MakePeerSyntheticPortHostId(std::string_view peerHostId)
    {
        std::string suffix;
        suffix.reserve(11);
        for (char ch : peerHostId)
        {
            if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
            if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z'))
            {
                suffix.push_back(ch);
                if (suffix.size() == 11) break;
            }
        }
        if (suffix.empty())
        {
            return "PEER_LINK";
        }
        while (suffix.size() < 4)
        {
            suffix.push_back('0');
        }
        return "PEER_" + suffix;
    }

    inline Json::Value ToJson(PeerSmartPortClaim const& c)
    {
        Json::Object obj;
        auto normId = BleProtocol::NormalizeDeviceId(c.smartMonitorId);
        obj["smartMonitorId"] = normId ? *normId : c.smartMonitorId;
        obj["port"] = c.port;
        auto normOs = NormalizePortClaimHostOs(c.hostOs);
        obj["hostOs"] = normOs.empty() ? c.hostOs : normOs;
        obj["softDisconnected"] = c.softDisconnected;
        return Json::Value(std::move(obj));
    }

    inline std::optional<PeerSmartPortClaim> ParsePeerSmartPortClaim(Json::Value const& v)
    {
        if (!v.IsObject()) return std::nullopt;
        auto const* idVal = v.Get("smartMonitorId");
        auto const* portVal = v.Get("port");
        auto const* osVal = v.Get("hostOs");
        if (!idVal || !idVal->IsString() || !portVal || !portVal->IsInt() || !osVal || !osVal->IsString())
        {
            return std::nullopt;
        }
        auto normId = BleProtocol::NormalizeDeviceId(idVal->AsString());
        if (!normId) return std::nullopt;
        int64_t rawPort = portVal->AsInt64(0);
        if (rawPort < 0 || rawPort > 999 || !BleProtocol::IsValidSourceId(static_cast<int>(rawPort)))
        {
            return std::nullopt;
        }
        std::string normOs = NormalizePortClaimHostOs(osVal->AsString());
        if (normOs.empty()) return std::nullopt;

        PeerSmartPortClaim out{};
        out.smartMonitorId = std::move(*normId);
        out.port = static_cast<int>(rawPort);
        out.hostOs = std::move(normOs);
        if (auto const* sdVal = v.Get("softDisconnected"); sdVal && sdVal->IsBool())
        {
            out.softDisconnected = sdVal->AsBool(false);
        }
        return out;
    }

    inline std::vector<PeerSmartPortClaim> CanonicalizeSmartPortClaims(
        std::vector<PeerSmartPortClaim> const& rawClaims)
    {
        std::vector<PeerSmartPortClaim> normalized;
        normalized.reserve(rawClaims.size());
        for (auto const& claim : rawClaims)
        {
            auto normId = BleProtocol::NormalizeDeviceId(claim.smartMonitorId);
            if (!normId || !BleProtocol::IsValidSourceId(claim.port)) continue;
            auto normOs = NormalizePortClaimHostOs(claim.hostOs);
            if (normOs.empty()) continue;
            normalized.push_back(PeerSmartPortClaim{
                std::move(*normId),
                claim.port,
                std::move(normOs),
                claim.softDisconnected,
            });
        }
        std::stable_sort(normalized.begin(), normalized.end(),
            [](PeerSmartPortClaim const& a, PeerSmartPortClaim const& b) {
                if (a.smartMonitorId != b.smartMonitorId) return a.smartMonitorId < b.smartMonitorId;
                return a.port < b.port;
            });
        auto last = std::unique(normalized.begin(), normalized.end(),
            [](PeerSmartPortClaim const& a, PeerSmartPortClaim const& b) {
                return a.smartMonitorId == b.smartMonitorId && a.port == b.port;
            });
        normalized.erase(last, normalized.end());
        return normalized;
    }

    // 归一化连接介质标签：仅允许 "wired" / "wifi" / "unknown"（大小写不敏感，其它值一律 "unknown"）
    inline std::string NormalizeTransportTag(std::string_view raw)
    {
        std::string lower;
        lower.reserve(raw.size());
        for (char ch : raw)
        {
            lower.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch);
        }
        if (lower == "wired" || lower == "ethernet") return "wired";
        if (lower == "wifi" || lower == "wi-fi" || lower == "wireless") return "wifi";
        return "unknown";
    }

    inline Json::Value ToJson(PeerDisplayDescriptor const& d)
    {
        Json::Object obj;
        obj["displayKey"] = d.displayKey;
        obj["name"] = d.name;
        obj["pnpId"] = d.pnpId;
        obj["serialNumber"] = static_cast<int64_t>(d.serialNumber);
        obj["boundsX"] = d.boundsX;
        obj["boundsY"] = d.boundsY;
        obj["boundsW"] = d.boundsW;
        obj["boundsH"] = d.boundsH;
        obj["pixelWidth"] = d.pixelWidth;
        obj["pixelHeight"] = d.pixelHeight;
        obj["scaleFactor"] = d.scaleFactor;
        obj["rotationDegrees"] = d.rotationDegrees;
        obj["orientedWidthMm"] = d.orientedWidthMm;
        obj["orientedHeightMm"] = d.orientedHeightMm;
        obj["isActive"] = d.isActive;
        obj["isBuiltin"] = d.isBuiltin;
        obj["isPrimary"] = d.isPrimary;
        obj["isSmartMonitor"] = d.isSmartMonitor;
        if (auto normSmartId = BleProtocol::NormalizeDeviceId(d.smartMonitorId))
        {
            obj["smartMonitorId"] = *normSmartId;
        }
        obj["supportsDdcInput"] = d.supportsDdcInput;
        obj["anchoredVcp60"] = d.anchoredVcp60;
        if (d.manufactureWeek >= 1 && d.manufactureWeek <= 54)
        {
            obj["manufactureWeek"] = d.manufactureWeek;
        }
        if (d.manufactureYear >= 1990 && d.manufactureYear <= 2245)
        {
            obj["manufactureYear"] = d.manufactureYear;
        }
        if (auto normTransport = NormalizeDisplayTransportFamily(d.transportFamily); !normTransport.empty())
        {
            obj["transportFamily"] = std::move(normTransport);
        }
        if (d.refreshRateHz > 0)
        {
            obj["refreshRateHz"] = d.refreshRateHz;
        }
        if (d.brightnessPercent >= 0 && d.brightnessPercent <= 100)
        {
            obj["brightnessPercent"] = d.brightnessPercent;
        }
        return Json::Value(std::move(obj));
    }

    inline std::optional<PeerDisplayDescriptor> ParsePeerDisplayDescriptor(Json::Value const& v)
    {
        if (!v.IsObject()) return std::nullopt;
        PeerDisplayDescriptor d{};
        if (auto const* p = v.Get("displayKey")) d.displayKey = p->AsString();
        if (auto const* p = v.Get("name")) d.name = p->AsString();
        if (auto const* p = v.Get("pnpId")) d.pnpId = p->AsString();
        if (auto const* p = v.Get("serialNumber")) d.serialNumber = static_cast<uint32_t>(p->AsInt64());
        if (auto const* p = v.Get("boundsX")) d.boundsX = p->AsDouble();
        if (auto const* p = v.Get("boundsY")) d.boundsY = p->AsDouble();
        if (auto const* p = v.Get("boundsW")) d.boundsW = p->AsDouble();
        if (auto const* p = v.Get("boundsH")) d.boundsH = p->AsDouble();
        if (auto const* p = v.Get("pixelWidth")) d.pixelWidth = static_cast<int>(p->AsInt64());
        if (auto const* p = v.Get("pixelHeight")) d.pixelHeight = static_cast<int>(p->AsInt64());
        if (auto const* p = v.Get("scaleFactor")) d.scaleFactor = p->AsDouble(1.0);
        if (auto const* p = v.Get("rotationDegrees")) d.rotationDegrees = static_cast<int>(p->AsInt64());
        if (auto const* p = v.Get("orientedWidthMm")) d.orientedWidthMm = p->AsDouble();
        if (auto const* p = v.Get("orientedHeightMm")) d.orientedHeightMm = p->AsDouble();
        if (auto const* p = v.Get("isActive")) d.isActive = p->AsBool(true);
        if (auto const* p = v.Get("isBuiltin")) d.isBuiltin = p->AsBool(false);
        if (auto const* p = v.Get("isPrimary")) d.isPrimary = p->AsBool(false);
        if (auto const* p = v.Get("isSmartMonitor")) d.isSmartMonitor = p->AsBool();
        if (auto const* p = v.Get("smartMonitorId")) d.smartMonitorId = BleProtocol::NormalizeDeviceId(p->AsString()).value_or("");
        if (auto const* p = v.Get("supportsDdcInput")) d.supportsDdcInput = p->AsBool();
        if (auto const* p = v.Get("anchoredVcp60")) d.anchoredVcp60 = static_cast<int>(p->AsInt64());
        if (auto const* p = v.Get("manufactureWeek"); p && p->IsNumber())
        {
            int const w = static_cast<int>(p->AsInt64(0));
            if (w >= 1 && w <= 54) d.manufactureWeek = w;
        }
        if (auto const* p = v.Get("manufactureYear"); p && p->IsNumber())
        {
            int const y = static_cast<int>(p->AsInt64(0));
            if (y >= 1990 && y <= 2245) d.manufactureYear = y;
        }
        if (auto const* p = v.Get("transportFamily"); p && p->IsString())
        {
            d.transportFamily = NormalizeDisplayTransportFamily(p->AsString());
        }
        if (auto const* p = v.Get("refreshRateHz"); p && p->IsNumber())
        {
            int64_t const hz = p->AsInt64(0);
            d.refreshRateHz = hz > 0 ? static_cast<int>((std::min<int64_t>)(hz, 1000000LL)) : 0;
        }
        if (auto const* p = v.Get("brightnessPercent"); p && p->IsNumber())
        {
            int64_t const pct = p->AsInt64(-1);
            if (pct >= 0 && pct <= 100)
            {
                d.brightnessPercent = static_cast<int>(pct);
            }
        }
        return d;
    }

    inline Json::Value ToJson(PeerAdvertisedEndpoint const& e)
    {
        Json::Object obj;
        obj["ip"] = e.ip;
        obj["family"] = e.family;
        obj["transport"] = NormalizeTransportTag(e.transport);
        obj["isLinkLocal"] = e.isLinkLocal;
        obj["ctrlPort"] = static_cast<int64_t>(e.ctrlPort);
        obj["bulkPort"] = static_cast<int64_t>(e.bulkPort);
        return Json::Value(std::move(obj));
    }

    inline std::optional<PeerAdvertisedEndpoint> ParsePeerAdvertisedEndpoint(Json::Value const& v)
    {
        if (!v.IsObject()) return std::nullopt;
        PeerAdvertisedEndpoint e{};
        if (auto const* p = v.Get("ip")) e.ip = p->AsString();
        if (auto const* p = v.Get("family")) e.family = p->AsString();
        if (auto const* p = v.Get("transport")) e.transport = NormalizeTransportTag(p->AsString());
        else e.transport = "unknown";
        if (auto const* p = v.Get("isLinkLocal")) e.isLinkLocal = p->AsBool(false);
        if (auto const* p = v.Get("ctrlPort"))
        {
            int64_t port = p->AsInt64(kTcpControlPort);
            if (port > 0 && port <= 65535) e.ctrlPort = static_cast<uint16_t>(port);
        }
        if (auto const* p = v.Get("bulkPort"))
        {
            int64_t port = p->AsInt64(kTcpBulkPort);
            if (port > 0 && port <= 65535) e.bulkPort = static_cast<uint16_t>(port);
        }
        if (e.ip.empty()) return std::nullopt;
        if (e.family != "ipv4" && e.family != "ipv6")
        {
            e.family = (e.ip.find(':') != std::string::npos) ? "ipv6" : "ipv4";
        }
        return e;
    }

    inline std::string SerializePeerHostTopology(PeerHostTopology const& topo)
    {
        Json::Object obj;
        if (topo.supportsDisplayHandoff) obj["supportsDisplayHandoff"] = true;
        if (topo.supportsDisplayHandoff && topo.supportsRebuildProxy) obj["supportsRebuildProxy"] = true;
        if (topo.supportsDisplayIdentify) obj["supportsDisplayIdentify"] = true;
        if (topo.rawUnscaledMouseDeltaSupported) obj["rawUnscaledMouseDeltaSupported"] = true;
        if (auto speed = topo.systemMouseSpeedScale; speed && *speed > 0.0 && std::isfinite(*speed))
            obj["systemMouseSpeedScale"] = *speed;
        if (topo.crossMouseSpeed) AddCrossMouseSpeed(obj, *topo.crossMouseSpeed);
        if ((topo.hasClipboardClock || topo.clipboardClock) && topo.clipboardClock <= kMaxClipboardClock)
            obj["clipboardClock"] = topo.clipboardClock;
        if (topo.clipboardClockRequest && topo.clipboardClockRequest <= kMaxClipboardClockId)
            obj["clipboardClockRequest"] = topo.clipboardClockRequest;
        if (topo.clipboardClockReply && topo.clipboardClockReply <= kMaxClipboardClockId)
            obj["clipboardClockReply"] = topo.clipboardClockReply;
        obj["hostId"] = topo.hostId;
        obj["hostName"] = topo.hostName;
        obj["os"] = NormalizeOsTag(topo.os);
        obj["activeDisplayCount"] = topo.activeDisplayCount;
        Json::Array arr;
        arr.reserve(topo.displays.size());
        for (auto const& d : topo.displays)
        {
            arr.push_back(ToJson(d));
        }
        obj["displays"] = std::move(arr);
        if (!topo.localTransport.empty())
        {
            obj["localTransport"] = NormalizeTransportTag(topo.localTransport);
        }
        obj["localLinkLocal"] = topo.localLinkLocal;
        if (!topo.advertisedEndpoints.empty())
        {
            Json::Array eps;
            eps.reserve(topo.advertisedEndpoints.size());
            for (auto const& e : topo.advertisedEndpoints)
            {
                eps.push_back(ToJson(e));
            }
            obj["advertisedEndpoints"] = std::move(eps);
        }
        if (!topo.smartPortClaims.empty())
        {
            auto canonical = CanonicalizeSmartPortClaims(topo.smartPortClaims);
            if (!canonical.empty())
            {
                Json::Array claims;
                claims.reserve(canonical.size());
                for (auto const& c : canonical)
                {
                    claims.push_back(ToJson(c));
                }
                obj["smartPortClaims"] = std::move(claims);
            }
        }
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::optional<PeerHostTopology> ParsePeerHostTopology(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        PeerHostTopology topo{};
        if (auto const* flag = root->Get("supportsDisplayHandoff"))
            topo.supportsDisplayHandoff = flag->IsBool() && flag->AsBool(false);
        if (auto const* flag = root->Get("supportsRebuildProxy"))
            topo.supportsRebuildProxy = topo.supportsDisplayHandoff && flag->IsBool() && flag->AsBool(false);
        if (auto const* flag = root->Get("supportsDisplayIdentify"))
            topo.supportsDisplayIdentify = flag->AsBool(false);
        if (auto const* raw = root->Get("rawUnscaledMouseDeltaSupported"))
            topo.rawUnscaledMouseDeltaSupported = raw->AsBool(false);
        if (auto const* speed = root->Get("systemMouseSpeedScale"); speed && speed->IsNumber()
            && speed->AsDouble() > 0.0 && std::isfinite(speed->AsDouble()))
            topo.systemMouseSpeedScale = speed->AsDouble();
        topo.crossMouseSpeed = ParseCrossMouseSpeed(*root);
        if (auto clock = ParseClipboardClockValue(root->Get("clipboardClock")))
        {
            topo.clipboardClock = *clock;
            topo.hasClipboardClock = true;
        }
        topo.clipboardClockRequest = ParseClipboardClockValue(root->Get("clipboardClockRequest")).value_or(0);
        topo.clipboardClockReply = ParseClipboardClockValue(root->Get("clipboardClockReply")).value_or(0);
        if (auto const* p = root->Get("hostId")) topo.hostId = p->AsString();
        if (auto const* p = root->Get("hostName")) topo.hostName = p->AsString();
        if (auto const* p = root->Get("os")) topo.os = NormalizeOsTag(p->AsString());
        if (auto const* p = root->Get("activeDisplayCount")) topo.activeDisplayCount = static_cast<int>(p->AsInt64());
        if (auto const* p = root->Get("localTransport")) topo.localTransport = NormalizeTransportTag(p->AsString());
        if (auto const* p = root->Get("localLinkLocal")) topo.localLinkLocal = p->AsBool(false);
        if (auto const* p = root->Get("displays"); p && p->AsArray())
        {
            for (auto const& item : *p->AsArray())
            {
                if (auto parsed = ParsePeerDisplayDescriptor(item))
                {
                    topo.displays.push_back(std::move(*parsed));
                }
            }
        }
        if (auto const* p = root->Get("advertisedEndpoints"); p && p->AsArray())
        {
            for (auto const& item : *p->AsArray())
            {
                if (auto parsed = ParsePeerAdvertisedEndpoint(item))
                {
                    topo.advertisedEndpoints.push_back(std::move(*parsed));
                }
            }
        }
        if (auto const* p = root->Get("smartPortClaims"); p && p->AsArray())
        {
            std::vector<PeerSmartPortClaim> rawClaims;
            rawClaims.reserve(p->AsArray()->size());
            for (auto const& item : *p->AsArray())
            {
                if (auto parsed = ParsePeerSmartPortClaim(item))
                {
                    rawClaims.push_back(std::move(*parsed));
                }
            }
            topo.smartPortClaims = CanonicalizeSmartPortClaims(rawClaims);
        }
        if (topo.hostId.empty()) return std::nullopt;
        return topo;
    }

    // —— Section 3.1b: Physical Display Topology Config (Wire 0x11 + Local Persistence, CONTRACT.md §2) ——

    inline constexpr size_t kMaxPhysicalTopologyPortsPerMonitor = 8;
    inline constexpr size_t kMaxPendingSplitGroups = 16;

    inline std::string NormalizePhysicalPortKind(std::string_view raw)
    {
        auto trimmed = BleProtocol::Detail::TrimAscii(raw);
        std::string lower;
        lower.reserve(trimmed.size());
        for (char ch : trimmed)
        {
            lower.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch);
        }
        if (lower == "dp" || lower == "displayport") return "dp";
        if (lower == "hdmi") return "hdmi";
        if (lower == "usbc" || lower == "usb-c" || lower == "typec" || lower == "type-c") return "usbc";
        return "other";
    }

    inline std::string DefaultPhysicalPortLabel(std::string_view kind)
    {
        auto norm = NormalizePhysicalPortKind(kind);
        if (norm == "dp") return "DP";
        if (norm == "hdmi") return "HDMI";
        if (norm == "usbc") return "USB-C";
        return "\xE4\xBF\xA1\xE5\x8F\xB7\xE5\x8F\xA3"; // 信号口
    }

    inline std::optional<std::string> NormalizeOptionalTrimmedString(std::optional<std::string> const& raw)
    {
        if (!raw.has_value()) return std::nullopt;
        auto trimmed = BleProtocol::Detail::TrimAscii(*raw);
        if (trimmed.empty()) return std::nullopt;
        return std::string(trimmed);
    }

    inline std::string TruncateUtf8CodePointsStrict(std::string_view src, size_t maxCodePoints)
    {
        if (maxCodePoints == 0) return {};
        std::string out;
        out.reserve((std::min)(src.size(), maxCodePoints * 4u));
        size_t i = 0;
        size_t count = 0;
        size_t const n = src.size();
        while (i < n && count < maxCodePoints)
        {
            unsigned char const b0 = static_cast<unsigned char>(src[i]);
            size_t seqLen = 1;
            if (b0 < 0x80u)
            {
                seqLen = 1;
            }
            else if ((b0 & 0xE0u) == 0xC0u && i + 1 < n
                     && (static_cast<unsigned char>(src[i + 1]) & 0xC0u) == 0x80u)
            {
                seqLen = 2;
            }
            else if ((b0 & 0xF0u) == 0xE0u && i + 2 < n
                     && (static_cast<unsigned char>(src[i + 1]) & 0xC0u) == 0x80u
                     && (static_cast<unsigned char>(src[i + 2]) & 0xC0u) == 0x80u)
            {
                seqLen = 3;
            }
            else if ((b0 & 0xF8u) == 0xF0u && i + 3 < n
                     && (static_cast<unsigned char>(src[i + 1]) & 0xC0u) == 0x80u
                     && (static_cast<unsigned char>(src[i + 2]) & 0xC0u) == 0x80u
                     && (static_cast<unsigned char>(src[i + 3]) & 0xC0u) == 0x80u)
            {
                seqLen = 4;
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

    inline std::vector<std::string> CanonicalizePhysicalSplitPairs(std::vector<std::string> const& rawPairs)
    {
        std::vector<std::string> out;
        out.reserve(rawPairs.size());
        for (auto const& p : rawPairs)
        {
            auto trimmed = BleProtocol::Detail::TrimAscii(p);
            if (!trimmed.empty())
            {
                out.emplace_back(trimmed);
            }
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

    struct PhysicalPortEntry
    {
        std::string portId;
        std::string kind{ "other" }; // "dp" | "hdmi" | "usbc" | "other"
        std::string label;
        std::optional<std::string> hostId;
        std::optional<std::string> endpointKey;
        bool confirmed{ false };
        bool detected{ false };

        bool operator==(PhysicalPortEntry const&) const = default;
    };

    // A shared label is user input, not an EDID name. Validate before using it
    // locally as well as when decoding a peer's saved topology.
    inline std::optional<std::string> NormalizeSharedDisplayName(std::string_view text)
    {
        constexpr size_t maxScalars = 16;
        constexpr std::string_view spaces = " \t\r\n";
        auto const first = text.find_first_not_of(spaces);
        if (first == text.npos) return std::nullopt;
        text = text.substr(first, text.find_last_not_of(spaces) - first + 1);
        if (!DisplayIdentify::ValidText(text, maxScalars * 4) || text.find_first_of("<>&\"'") != text.npos)
            return std::nullopt;
        size_t count = 0;
        for (unsigned char ch : text)
            if ((ch & 0xc0u) != 0x80u && ++count > maxScalars) return std::nullopt;
        return std::string(text);
    }

    // Keep the wire clock exact for peers that represent JSON numbers as doubles.
    inline constexpr int64_t kMaxSharedNameTime = 9007199254740991LL;

    inline constexpr int64_t SharedNameTime(int64_t value) noexcept
    {
        return value > 0 && value <= kMaxSharedNameTime ? value : 0;
    }

    struct PhysicalMergedGroup
    {
        std::string groupId;
        std::vector<std::string> endpointKeys;
        std::optional<std::string> activePortId;
        std::vector<PhysicalPortEntry> ports;
        std::optional<std::string> sharedName;
        int64_t sharedNameUpdatedAtMs{ 0 };

        bool operator==(PhysicalMergedGroup const&) const = default;
    };

    struct PhysicalStandaloneOverride
    {
        std::string endpointKey;
        std::optional<std::string> activePortId;
        std::vector<PhysicalPortEntry> ports;

        bool operator==(PhysicalStandaloneOverride const&) const = default;
    };

    struct PhysicalTopologyConfig
    {
        uint64_t revision{ 0 };
        int64_t updatedAtMs{ 0 };
        std::string originHostId;
        std::vector<PhysicalMergedGroup> mergedGroups;
        std::vector<PhysicalStandaloneOverride> standaloneOverrides;
        std::vector<std::string> splitPairs;
        bool manualAttributionOnly{ false };
        std::vector<PhysicalMergedGroup> pendingSplitGroups;

        bool IsEmpty() const noexcept
        {
            return revision == 0
                && mergedGroups.empty()
                && standaloneOverrides.empty()
                && splitPairs.empty()
                && pendingSplitGroups.empty();
        }

        bool IsDefaultEmpty() const noexcept { return IsEmpty(); }

        bool operator==(PhysicalTopologyConfig const&) const = default;
    };

    inline Json::Value ToJson(PhysicalPortEntry const& port)
    {
        Json::Object obj;
        obj["portId"] = port.portId;
        std::string const normKind = NormalizePhysicalPortKind(port.kind);
        obj["kind"] = normKind;
        std::string const lbl = port.label.empty()
            ? DefaultPhysicalPortLabel(normKind)
            : TruncateUtf8CodePointsStrict(port.label, 32);
        obj["label"] = lbl;
        if (auto h = NormalizeOptionalTrimmedString(port.hostId))
        {
            obj["hostId"] = *h;
        }
        if (auto ep = NormalizeOptionalTrimmedString(port.endpointKey))
        {
            obj["endpointKey"] = *ep;
        }
        obj["confirmed"] = port.confirmed;
        obj["detected"] = port.detected;
        return Json::Value(std::move(obj));
    }

    inline std::optional<PhysicalPortEntry> ParsePhysicalPortEntry(Json::Value const& v)
    {
        if (!v.IsObject()) return std::nullopt;
        PhysicalPortEntry out{};
        if (auto const* p = v.Get("portId"); p && p->IsString())
        {
            out.portId = std::string(BleProtocol::Detail::TrimAscii(p->AsString()));
        }
        if (out.portId.empty()) return std::nullopt;
        if (auto const* p = v.Get("kind"); p && p->IsString())
        {
            out.kind = NormalizePhysicalPortKind(p->AsString());
        }
        else
        {
            out.kind = "other";
        }
        if (auto const* p = v.Get("label"); p && p->IsString())
        {
            out.label = TruncateUtf8CodePointsStrict(p->AsString(), 32);
        }
        if (out.label.empty())
        {
            out.label = DefaultPhysicalPortLabel(out.kind);
        }
        if (auto const* p = v.Get("hostId"); p && p->IsString())
        {
            out.hostId = NormalizeOptionalTrimmedString(p->AsString());
        }
        if (auto const* p = v.Get("endpointKey"); p && p->IsString())
        {
            out.endpointKey = NormalizeOptionalTrimmedString(p->AsString());
        }
        if (auto const* p = v.Get("confirmed"); p && p->IsBool())
        {
            out.confirmed = p->AsBool(false);
        }
        if (auto const* p = v.Get("detected"); p && p->IsBool())
        {
            out.detected = p->AsBool(false);
        }
        return out;
    }

    inline Json::Value ToJson(PhysicalMergedGroup const& group)
    {
        Json::Object obj;
        obj["groupId"] = group.groupId;
        if (group.sharedName)
        {
            if (auto name = NormalizeSharedDisplayName(*group.sharedName))
            {
                obj["sharedName"] = *name;
                if (auto const stamp = SharedNameTime(group.sharedNameUpdatedAtMs))
                    obj["sharedNameUpdatedAtMs"] = stamp;
            }
        }
        Json::Array eps;
        eps.reserve(group.endpointKeys.size());
        for (auto const& ep : group.endpointKeys)
        {
            eps.emplace_back(ep);
        }
        obj["endpointKeys"] = std::move(eps);
        if (auto act = NormalizeOptionalTrimmedString(group.activePortId))
        {
            obj["activePortId"] = *act;
        }
        Json::Array ports;
        size_t const portCount = (std::min)(group.ports.size(), kMaxPhysicalTopologyPortsPerMonitor);
        ports.reserve(portCount);
        for (size_t i = 0; i < portCount; ++i)
        {
            ports.push_back(ToJson(group.ports[i]));
        }
        obj["ports"] = std::move(ports);
        return Json::Value(std::move(obj));
    }

    inline std::optional<PhysicalMergedGroup> ParsePhysicalMergedGroup(Json::Value const& v)
    {
        if (!v.IsObject()) return std::nullopt;
        PhysicalMergedGroup out{};
        if (auto const* p = v.Get("groupId"); p && p->IsString())
        {
            out.groupId = std::string(BleProtocol::Detail::TrimAscii(p->AsString()));
        }
        if (out.groupId.empty()) return std::nullopt;
        if (auto const* p = v.Get("sharedName"); p && p->IsString())
            out.sharedName = NormalizeSharedDisplayName(p->AsString());
        if (auto const* p = v.Get("sharedNameUpdatedAtMs"); out.sharedName && p && p->IsInt())
            out.sharedNameUpdatedAtMs = SharedNameTime(p->AsInt64());
        if (auto const* p = v.Get("endpointKeys"); p && p->AsArray())
        {
            for (auto const& item : *p->AsArray())
            {
                if (item.IsString())
                {
                    auto const endpoint = item.AsString();
                    auto const trimmed = BleProtocol::Detail::TrimAscii(endpoint);
                    if (!trimmed.empty())
                    {
                        out.endpointKeys.emplace_back(trimmed);
                    }
                }
            }
        }
        if (auto const* p = v.Get("activePortId"); p && p->IsString())
        {
            out.activePortId = NormalizeOptionalTrimmedString(p->AsString());
        }
        if (auto const* p = v.Get("ports"); p && p->AsArray())
        {
            for (auto const& item : *p->AsArray())
            {
                if (out.ports.size() >= kMaxPhysicalTopologyPortsPerMonitor) break;
                if (auto parsed = ParsePhysicalPortEntry(item))
                {
                    out.ports.push_back(std::move(*parsed));
                }
            }
        }
        return out;
    }

    inline Json::Value ToJson(PhysicalStandaloneOverride const& ov)
    {
        Json::Object obj;
        obj["endpointKey"] = ov.endpointKey;
        if (auto act = NormalizeOptionalTrimmedString(ov.activePortId))
        {
            obj["activePortId"] = *act;
        }
        Json::Array ports;
        size_t const portCount = (std::min)(ov.ports.size(), kMaxPhysicalTopologyPortsPerMonitor);
        ports.reserve(portCount);
        for (size_t i = 0; i < portCount; ++i)
        {
            ports.push_back(ToJson(ov.ports[i]));
        }
        obj["ports"] = std::move(ports);
        return Json::Value(std::move(obj));
    }

    inline std::optional<PhysicalStandaloneOverride> ParsePhysicalStandaloneOverride(Json::Value const& v)
    {
        if (!v.IsObject()) return std::nullopt;
        PhysicalStandaloneOverride out{};
        if (auto const* p = v.Get("endpointKey"); p && p->IsString())
        {
            out.endpointKey = std::string(BleProtocol::Detail::TrimAscii(p->AsString()));
        }
        if (out.endpointKey.empty()) return std::nullopt;
        if (auto const* p = v.Get("activePortId"); p && p->IsString())
        {
            out.activePortId = NormalizeOptionalTrimmedString(p->AsString());
        }
        if (auto const* p = v.Get("ports"); p && p->AsArray())
        {
            for (auto const& item : *p->AsArray())
            {
                if (out.ports.size() >= kMaxPhysicalTopologyPortsPerMonitor) break;
                if (auto parsed = ParsePhysicalPortEntry(item))
                {
                    out.ports.push_back(std::move(*parsed));
                }
            }
        }
        return out;
    }

    inline Json::Value ToJson(PhysicalTopologyConfig const& cfg)
    {
        Json::Object obj;
        obj["revision"] = static_cast<int64_t>(cfg.revision);
        obj["updatedAtMs"] = cfg.updatedAtMs;
        obj["originHostId"] = cfg.originHostId;
        Json::Array groups;
        groups.reserve(cfg.mergedGroups.size());
        for (auto const& g : cfg.mergedGroups)
        {
            groups.push_back(ToJson(g));
        }
        obj["mergedGroups"] = std::move(groups);
        Json::Array pending;
        for (auto const& group : cfg.pendingSplitGroups)
        {
            if (pending.size() >= kMaxPendingSplitGroups) break;
            pending.push_back(ToJson(group));
        }
        if (!pending.empty()) obj["pendingSplitGroups"] = std::move(pending);

        Json::Array overrides;
        overrides.reserve(cfg.standaloneOverrides.size());
        for (auto const& ov : cfg.standaloneOverrides)
        {
            overrides.push_back(ToJson(ov));
        }
        obj["standaloneOverrides"] = std::move(overrides);

        auto canonicalPairs = CanonicalizePhysicalSplitPairs(cfg.splitPairs);
        Json::Array pairs;
        pairs.reserve(canonicalPairs.size());
        for (auto const& sp : canonicalPairs)
        {
            pairs.emplace_back(sp);
        }
        obj["splitPairs"] = std::move(pairs);
        if (cfg.manualAttributionOnly)
        {
            obj["manualAttributionOnly"] = true;
        }
        return Json::Value(std::move(obj));
    }

    inline std::optional<PhysicalTopologyConfig> ParsePhysicalTopologyConfigValue(Json::Value const& v)
    {
        if (!v.IsObject()) return std::nullopt;
        PhysicalTopologyConfig out{};
        if (auto const* p = v.Get("revision"); p && p->IsNumber())
        {
            int64_t const rev = p->AsInt64(0);
            out.revision = rev > 0 ? static_cast<uint64_t>(rev) : 0ULL;
        }
        if (auto const* p = v.Get("updatedAtMs"); p && p->IsNumber())
        {
            out.updatedAtMs = p->AsInt64(0);
        }
        if (auto const* p = v.Get("originHostId"); p && p->IsString())
        {
            out.originHostId = p->AsString();
        }
        if (auto const* p = v.Get("mergedGroups"); p && p->AsArray())
        {
            for (auto const& item : *p->AsArray())
            {
                if (auto parsed = ParsePhysicalMergedGroup(item))
                {
                    out.mergedGroups.push_back(std::move(*parsed));
                }
            }
        }
        if (auto const* p = v.Get("pendingSplitGroups"); p && p->AsArray())
        {
            for (auto const& item : *p->AsArray())
            {
                if (out.pendingSplitGroups.size() >= kMaxPendingSplitGroups) break;
                if (auto parsed = ParsePhysicalMergedGroup(item))
                {
                    parsed->activePortId.reset();
                    out.pendingSplitGroups.push_back(std::move(*parsed));
                }
            }
        }
        if (auto const* p = v.Get("standaloneOverrides"); p && p->AsArray())
        {
            for (auto const& item : *p->AsArray())
            {
                if (auto parsed = ParsePhysicalStandaloneOverride(item))
                {
                    out.standaloneOverrides.push_back(std::move(*parsed));
                }
            }
        }
        if (auto const* p = v.Get("splitPairs"); p && p->AsArray())
        {
            std::vector<std::string> rawPairs;
            for (auto const& item : *p->AsArray())
            {
                if (item.IsString())
                {
                    rawPairs.push_back(item.AsString());
                }
            }
            out.splitPairs = CanonicalizePhysicalSplitPairs(rawPairs);
        }
        if (auto const* p = v.Get("manualAttributionOnly"); p && p->IsBool())
        {
            out.manualAttributionOnly = p->AsBool(false);
        }
        return out;
    }

    inline std::string SerializePhysicalTopologyConfig(PhysicalTopologyConfig const& cfg)
    {
        return Json::Stringify(ToJson(cfg));
    }

    inline std::optional<PhysicalTopologyConfig> ParsePhysicalTopologyConfig(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root) return std::nullopt;
        return ParsePhysicalTopologyConfigValue(*root);
    }

    // —— Section 3.1: UnifiedWorkspaceLayout (0x11 SharedLayoutSync v2) ——

    struct UnifiedDisplayPlacement
    {
        std::string hostId;
        std::string hostOs{ "windows" }; // "macos" | "windows"
        std::string hostName;
        std::string displayKey;
        std::string pnpId;
        uint32_t serialNumber{ 0 };
        std::string name;
        bool isBuiltin{ false };
        bool isPrimary{ false };
        int rotationDegrees{ 0 };
        double widthMm{ 597.0 };
        double heightMm{ 336.0 };
        double logicalW{ 1920.0 };
        double logicalH{ 1080.0 };
        double xMm{ 0.0 };
        double yMm{ 0.0 };
        std::string smartMonitorId; // 可选：归一化 8 位大写 hex 蓝牙短 ID（如 "EA46C887"），置于末尾保持聚合初始化兼容

        double RightMm() const noexcept { return xMm + widthMm; }
        double BottomMm() const noexcept { return yMm + heightMm; }
        double MidXMm() const noexcept { return xMm + widthMm * 0.5; }
        double MidYMm() const noexcept { return yMm + heightMm * 0.5; }

        bool operator==(UnifiedDisplayPlacement const&) const = default;
    };

    // —— 显示器物理常量记录（权威坐标槽位）——
    // rotationDegrees: -1 = 未设置；有效值归一化为 0 / 90 / 180 / 270。
    //
    // 第 1 层（mergedGroup 内全局共享）：xMm / yMm / updatedAtMs / widthMm / heightMm / rotationDegrees。
    // 第 2 层（每台主机端点独立托管，绝不跨主机复制，仅随旋转奇偶转置）：
    //   logicalWidth/Height（逻辑分辨率，≤0 = 未设置）、pixelWidth/Height（物理像素，≤0 = 未设置）、
    //   preferHiDPI（-1 未设置 / 0 / 1）、refreshRateHz（≤0 = 未设置）。旧版对端缺失这些字段时 JSON 100% 兼容。
    struct UnifiedDisplayOriginMm
    {
        double xMm{ 0.0 };
        double yMm{ 0.0 };
        int64_t updatedAtMs{ 0 };
        double widthMm{ 0.0 };
        double heightMm{ 0.0 };
        int rotationDegrees{ -1 };
        int logicalWidth{ 0 };
        int logicalHeight{ 0 };
        int pixelWidth{ 0 };
        int pixelHeight{ 0 };
        int preferHiDPI{ -1 };
        int refreshRateHz{ 0 };

        bool operator==(UnifiedDisplayOriginMm const&) const = default;
    };

    // 单个端点的显示模式托管（权威写入 / 初始播种时由调用方按 "hostId#displayKey" 提供）。
    struct DisplayModeCustody
    {
        int logicalWidth{ 0 };
        int logicalHeight{ 0 };
        int pixelWidth{ 0 };
        int pixelHeight{ 0 };
        int preferHiDPI{ -1 };
        int refreshRateHz{ 0 };

        bool operator==(DisplayModeCustody const&) const = default;
    };

    inline constexpr size_t kMaxRememberedDisplayOrigins = 32;
    inline constexpr double kSiblingRelocationThresholdMm = 15.0;

    // 拦截空串、全零 UUID（含花括号变体）与全零 EDID 键（如 "0000:0000:00000000"），防止幽灵显示器污染布局与记忆表。
    inline bool IsInvalidDisplayKey(std::string_view raw) noexcept
    {
        auto isWs = [](char ch) noexcept {
            return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
        };
        size_t start = 0;
        size_t end = raw.size();
        while (start < end && isWs(raw[start])) ++start;
        while (end > start && isWs(raw[end - 1])) --end;
        if (start >= end) return true;
        std::string_view trimmed = raw.substr(start, end - start);
        if (trimmed.size() >= 2 && trimmed.front() == '{' && trimmed.back() == '}')
        {
            trimmed.remove_prefix(1);
            trimmed.remove_suffix(1);
        }
        if (trimmed.empty()) return true;
        auto eqAsciiIgnoreCase = [](std::string_view a, std::string_view b) noexcept {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i)
            {
                unsigned char ca = static_cast<unsigned char>(a[i]);
                if (ca >= 'a' && ca <= 'z') ca = static_cast<unsigned char>(ca - 'a' + 'A');
                if (static_cast<char>(ca) != b[i]) return false;
            }
            return true;
        };
        return eqAsciiIgnoreCase(trimmed, "00000000-0000-0000-0000-000000000000")
            || eqAsciiIgnoreCase(trimmed, "0000:0000:00000000");
    }

    inline bool IsInvalidCompositeDisplayKey(std::string_view compositeKey, char sepChar) noexcept
    {
        size_t const sep = compositeKey.find(sepChar);
        if (sep == std::string_view::npos) return true;
        std::string_view host = compositeKey.substr(0, sep);
        std::string_view disp = compositeKey.substr(sep + 1);
        auto isWs = [](char ch) noexcept {
            return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
        };
        size_t hStart = 0;
        size_t hEnd = host.size();
        while (hStart < hEnd && isWs(host[hStart])) ++hStart;
        while (hEnd > hStart && isWs(host[hEnd - 1])) --hEnd;
        if (hStart >= hEnd) return true;
        return IsInvalidDisplayKey(disp);
    }

    inline bool IsInvalidRememberedDisplayOriginKey(std::string_view compositeKey) noexcept
    {
        return IsInvalidCompositeDisplayKey(compositeKey, '#');
    }

    inline bool IsInvalidEndpointKey(std::string_view endpointKey) noexcept
    {
        return IsInvalidCompositeDisplayKey(endpointKey, '|');
    }

    inline std::string MakeRememberedDisplayOriginKey(std::string_view hostId, std::string_view displayKey)
    {
        std::string key;
        key.reserve(hostId.size() + 1 + displayKey.size());
        key.append(hostId);
        key.push_back('#');
        key.append(displayKey);
        return key;
    }

    // 已知旋转角：((deg % 360) + 360) % 360 后就近吸附到 0 / 90 / 180 / 270。
    inline int NormalizeRotationDegrees(int deg) noexcept
    {
        int const wrapped = ((deg % 360) + 360) % 360;
        int const snapped = ((wrapped + 45) / 90) * 90;
        return snapped % 360;
    }

    // 可选旋转角：< 0 视为未设置（-1），否则归一化到 0 / 90 / 180 / 270。
    inline int NormalizeOptionalRotationDegrees(int raw) noexcept
    {
        return raw < 0 ? -1 : NormalizeRotationDegrees(raw);
    }

    // 90 / 270（归一化后）为竖屏朝向。
    inline bool IsPortraitRotation(int deg) noexcept
    {
        int const n = NormalizeRotationDegrees(deg);
        return n == 90 || n == 270;
    }

    // 按目标旋转的奇偶性对齐 (w, h)：竖屏 → w <= h，横屏 → w >= h；方形 / 非法尺寸 / 未设置旋转（< 0）原样返回。幂等。
    inline std::pair<int, int> AlignDimensionsToRotation(int w, int h, int targetRot) noexcept
    {
        if (w <= 0 || h <= 0 || targetRot < 0) return { w, h };
        bool const portrait = IsPortraitRotation(targetRot);
        if (portrait && w > h) return { h, w };
        if (!portrait && w < h) return { h, w };
        return { w, h };
    }

    inline std::pair<double, double> AlignPhysicalSizeToRotation(double wMm, double hMm, int targetRot) noexcept
    {
        if (!std::isfinite(wMm) || !std::isfinite(hMm) || wMm <= 0.0 || hMm <= 0.0 || targetRot < 0)
        {
            return { wMm, hMm };
        }
        bool const portrait = IsPortraitRotation(targetRot);
        if (portrait && wMm > hMm) return { hMm, wMm };
        if (!portrait && wMm < hMm) return { hMm, wMm };
        return { wMm, hMm };
    }

    inline Json::Value ToJson(UnifiedDisplayOriginMm const& v)
    {
        Json::Object pt;
        pt["xMm"] = v.xMm;
        pt["yMm"] = v.yMm;
        if (v.updatedAtMs > 0) pt["updatedAtMs"] = v.updatedAtMs;
        if (std::isfinite(v.widthMm) && v.widthMm > 0.0) pt["widthMm"] = v.widthMm;
        if (std::isfinite(v.heightMm) && v.heightMm > 0.0) pt["heightMm"] = v.heightMm;
        if (v.rotationDegrees >= 0) pt["rotationDegrees"] = NormalizeRotationDegrees(v.rotationDegrees);
        if (v.logicalWidth > 0) pt["logicalWidth"] = static_cast<int64_t>(v.logicalWidth);
        if (v.logicalHeight > 0) pt["logicalHeight"] = static_cast<int64_t>(v.logicalHeight);
        if (v.pixelWidth > 0) pt["pixelWidth"] = static_cast<int64_t>(v.pixelWidth);
        if (v.pixelHeight > 0) pt["pixelHeight"] = static_cast<int64_t>(v.pixelHeight);
        if (v.preferHiDPI >= 0) pt["preferHiDPI"] = (v.preferHiDPI != 0);
        if (v.refreshRateHz > 0) pt["refreshRateHz"] = static_cast<int64_t>(v.refreshRateHz);
        return Json::Value(std::move(pt));
    }

    inline std::optional<UnifiedDisplayOriginMm> ParseUnifiedDisplayOriginMm(Json::Value const& val)
    {
        if (!val.IsObject()) return std::nullopt;
        auto const* xVal = val.Get("xMm");
        auto const* yVal = val.Get("yMm");
        if (!xVal || !yVal || !xVal->IsNumber() || !yVal->IsNumber()) return std::nullopt;
        double const x = xVal->AsDouble(0.0);
        double const y = yVal->AsDouble(0.0);
        if (!std::isfinite(x) || !std::isfinite(y)) return std::nullopt;
        UnifiedDisplayOriginMm entry{ x, y };
        if (auto const* tsVal = val.Get("updatedAtMs"); tsVal && tsVal->IsNumber())
        {
            int64_t const ts = tsVal->AsInt64(0);
            if (ts > 0) entry.updatedAtMs = ts;
        }
        if (auto const* wVal = val.Get("widthMm"); wVal && wVal->IsNumber())
        {
            double const w = wVal->AsDouble(0.0);
            if (std::isfinite(w) && w > 0.0) entry.widthMm = w;
        }
        if (auto const* hVal = val.Get("heightMm"); hVal && hVal->IsNumber())
        {
            double const h = hVal->AsDouble(0.0);
            if (std::isfinite(h) && h > 0.0) entry.heightMm = h;
        }
        if (auto const* rVal = val.Get("rotationDegrees"); rVal && rVal->IsNumber())
        {
            double const r = rVal->AsDouble(-1.0);
            if (std::isfinite(r) && r >= 0.0 && r <= 1.0e9)
            {
                entry.rotationDegrees = NormalizeRotationDegrees(static_cast<int>(std::llround(r)));
            }
        }
        auto readPositiveInt = [&val](char const* name, int& dst) {
            if (auto const* nv = val.Get(name); nv && nv->IsNumber())
            {
                double const d = nv->AsDouble(0.0);
                if (std::isfinite(d) && d >= 1.0 && d <= 1.0e6) dst = static_cast<int>(std::llround(d));
            }
        };
        readPositiveInt("logicalWidth", entry.logicalWidth);
        readPositiveInt("logicalHeight", entry.logicalHeight);
        readPositiveInt("pixelWidth", entry.pixelWidth);
        readPositiveInt("pixelHeight", entry.pixelHeight);
        readPositiveInt("refreshRateHz", entry.refreshRateHz);
        if (auto const* hv = val.Get("preferHiDPI"); hv && hv->IsBool())
        {
            entry.preferHiDPI = hv->AsBool(false) ? 1 : 0;
        }
        return entry;
    }

    struct UnifiedWorkspaceLayout
    {
        int v{ kProtocolVersion };
        int64_t updatedAtMs{ 0 };
        std::string updatedByHostId;
        bool applyToSystem{ false };
        std::vector<UnifiedDisplayPlacement> displays;
        std::optional<PhysicalTopologyConfig> physicalTopology;
        bool sharedNamesOnly{ false };
        // 0x11 可选扩展：key = "hostId#displayKey" 的权威物理常量（xMm/yMm/尺寸/旋转），缺失 = 旧版对端
        std::optional<std::unordered_map<std::string, UnifiedDisplayOriginMm>> canonicalOrigins;

        bool IsEmpty() const noexcept { return displays.empty(); }

        bool operator==(UnifiedWorkspaceLayout const&) const = default;
    };

    inline Json::Value ToJson(UnifiedDisplayPlacement const& d)
    {
        Json::Object obj;
        obj["hostId"] = d.hostId;
        obj["hostOs"] = NormalizeOsTag(d.hostOs);
        obj["hostName"] = d.hostName;
        obj["displayKey"] = d.displayKey;
        obj["pnpId"] = d.pnpId;
        obj["serialNumber"] = static_cast<int64_t>(d.serialNumber);
        if (auto normSmartId = BleProtocol::NormalizeDeviceId(d.smartMonitorId))
        {
            obj["smartMonitorId"] = *normSmartId;
        }
        obj["name"] = d.name;
        obj["isBuiltin"] = d.isBuiltin;
        obj["isPrimary"] = d.isPrimary;
        obj["rotationDegrees"] = d.rotationDegrees;
        obj["widthMm"] = d.widthMm;
        obj["heightMm"] = d.heightMm;
        obj["logicalW"] = d.logicalW;
        obj["logicalH"] = d.logicalH;
        obj["xMm"] = d.xMm;
        obj["yMm"] = d.yMm;
        return Json::Value(std::move(obj));
    }

    inline std::optional<UnifiedDisplayPlacement> ParseUnifiedDisplayPlacement(Json::Value const& v)
    {
        if (!v.IsObject()) return std::nullopt;
        UnifiedDisplayPlacement d{};
        if (auto const* p = v.Get("hostId")) d.hostId = p->AsString();
        if (auto const* p = v.Get("hostOs")) d.hostOs = NormalizeOsTag(p->AsString());
        if (auto const* p = v.Get("hostName")) d.hostName = p->AsString();
        if (auto const* p = v.Get("displayKey")) d.displayKey = p->AsString();
        if (auto const* p = v.Get("pnpId")) d.pnpId = p->AsString();
        if (auto const* p = v.Get("serialNumber")) d.serialNumber = static_cast<uint32_t>(p->AsInt64());
        if (auto const* p = v.Get("smartMonitorId")) d.smartMonitorId = BleProtocol::NormalizeDeviceId(p->AsString()).value_or("");
        if (auto const* p = v.Get("name")) d.name = p->AsString();
        if (auto const* p = v.Get("isBuiltin")) d.isBuiltin = p->AsBool(false);
        if (auto const* p = v.Get("isPrimary")) d.isPrimary = p->AsBool(false);
        if (auto const* p = v.Get("rotationDegrees")) d.rotationDegrees = static_cast<int>(p->AsInt64());
        if (auto const* p = v.Get("widthMm")) d.widthMm = p->AsDouble(597.0);
        if (auto const* p = v.Get("heightMm")) d.heightMm = p->AsDouble(336.0);
        if (auto const* p = v.Get("logicalW")) d.logicalW = p->AsDouble(1920.0);
        if (auto const* p = v.Get("logicalH")) d.logicalH = p->AsDouble(1080.0);
        if (auto const* p = v.Get("xMm")) d.xMm = p->AsDouble(0.0);
        if (auto const* p = v.Get("yMm")) d.yMm = p->AsDouble(0.0);
        if (d.hostId.empty() || IsInvalidDisplayKey(d.displayKey)) return std::nullopt;
        return d;
    }

    inline Json::Value ToJson(UnifiedWorkspaceLayout const& layout)
    {
        Json::Object obj;
        obj["v"] = layout.v;
        obj["updatedAtMs"] = layout.updatedAtMs;
        obj["updatedByHostId"] = layout.updatedByHostId;
        obj["applyToSystem"] = layout.applyToSystem;
        if (layout.sharedNamesOnly) obj["sharedNamesOnly"] = true;
        Json::Array arr;
        arr.reserve(layout.displays.size());
        for (auto const& d : layout.displays)
        {
            if (IsInvalidDisplayKey(d.displayKey)) continue;
            arr.push_back(ToJson(d));
        }
        obj["displays"] = std::move(arr);
        if (layout.physicalTopology.has_value() && !layout.physicalTopology->IsEmpty())
        {
            obj["physicalTopology"] = ToJson(*layout.physicalTopology);
        }
        if (layout.canonicalOrigins.has_value() && !layout.canonicalOrigins->empty())
        {
            Json::Object origins;
            for (auto const& [k, v] : *layout.canonicalOrigins)
            {
                if (IsInvalidRememberedDisplayOriginKey(k) || !std::isfinite(v.xMm) || !std::isfinite(v.yMm)) continue;
                origins[k] = ToJson(v);
            }
            if (!origins.empty())
            {
                obj["canonicalOrigins"] = std::move(origins);
            }
        }
        return Json::Value(std::move(obj));
    }

    inline std::string SerializeUnifiedWorkspaceLayout(UnifiedWorkspaceLayout const& layout)
    {
        return Json::Stringify(ToJson(layout));
    }

    inline std::optional<UnifiedWorkspaceLayout> ParseUnifiedWorkspaceLayoutValue(Json::Value const& v)
    {
        if (!v.IsObject()) return std::nullopt;
        auto const* displaysVal = v.Get("displays");
        if (!displaysVal || !displaysVal->AsArray()) return std::nullopt;
        UnifiedWorkspaceLayout out{};
        if (auto const* p = v.Get("v")) out.v = static_cast<int>(p->AsInt64(kProtocolVersion));
        if (auto const* p = v.Get("updatedAtMs")) out.updatedAtMs = p->AsInt64();
        if (auto const* p = v.Get("updatedByHostId")) out.updatedByHostId = p->AsString();
        if (auto const* p = v.Get("applyToSystem")) out.applyToSystem = p->AsBool(false);
        if (auto const* p = v.Get("sharedNamesOnly")) out.sharedNamesOnly = p->AsBool(false);
        for (auto const& item : *displaysVal->AsArray())
        {
            if (auto parsed = ParseUnifiedDisplayPlacement(item))
            {
                out.displays.push_back(std::move(*parsed));
            }
        }
        if (auto const* pt = v.Get("physicalTopology"); pt && pt->IsObject())
        {
            if (auto parsedPt = ParsePhysicalTopologyConfigValue(*pt); parsedPt && !parsedPt->IsEmpty())
            {
                out.physicalTopology = std::move(*parsedPt);
            }
        }
        if (auto const* co = v.Get("canonicalOrigins"); co && co->IsObject())
        {
            if (auto const* mapObj = co->AsObject())
            {
                std::unordered_map<std::string, UnifiedDisplayOriginMm> parsed;
                for (auto const& [k, val] : *mapObj)
                {
                    if (IsInvalidRememberedDisplayOriginKey(k)) continue;
                    if (auto entry = ParseUnifiedDisplayOriginMm(val))
                    {
                        parsed[k] = *entry;
                    }
                }
                if (!parsed.empty())
                {
                    out.canonicalOrigins = std::move(parsed);
                }
            }
        }
        return out;
    }

    inline std::optional<UnifiedWorkspaceLayout> ParseUnifiedWorkspaceLayout(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root) return std::nullopt;
        return ParseUnifiedWorkspaceLayoutValue(*root);
    }

    // —— Section 3.2: SharedLayoutSync (0x11) ——

    struct PeerScreenAdjacency
    {
        std::string anchorHostId;
        std::string anchorDisplayKey;
        std::string peerHostId;
        std::string peerDisplayKey;
        std::string edgeOnAnchor{ "right" }; // "right" | "left" | "top" | "bottom"
        double offsetMm{ 0.0 };

        bool operator==(PeerScreenAdjacency const&) const = default;
    };

    struct SharedPeerLayout
    {
        int64_t revision{ 0 };
        std::string updatedByHostId;
        int64_t updatedAtMs{ 0 };
        PeerScreenAdjacency adjacency{};

        bool operator==(SharedPeerLayout const&) const = default;
    };

    inline Json::Value ToJson(SharedPeerLayout const& layout)
    {
        Json::Object adj;
        adj["anchorHostId"] = layout.adjacency.anchorHostId;
        adj["anchorDisplayKey"] = layout.adjacency.anchorDisplayKey;
        adj["peerHostId"] = layout.adjacency.peerHostId;
        adj["peerDisplayKey"] = layout.adjacency.peerDisplayKey;
        adj["edgeOnAnchor"] = layout.adjacency.edgeOnAnchor;
        adj["offsetMm"] = layout.adjacency.offsetMm;

        Json::Object obj;
        obj["revision"] = layout.revision;
        obj["updatedByHostId"] = layout.updatedByHostId;
        obj["updatedAtMs"] = layout.updatedAtMs;
        obj["adjacency"] = std::move(adj);
        return Json::Value(std::move(obj));
    }

    inline std::string SerializeSharedPeerLayout(SharedPeerLayout const& layout)
    {
        return Json::Stringify(ToJson(layout));
    }

    inline std::optional<SharedPeerLayout> ParseSharedPeerLayoutValue(Json::Value const& v)
    {
        if (!v.IsObject()) return std::nullopt;
        SharedPeerLayout out{};
        if (auto const* p = v.Get("revision")) out.revision = p->AsInt64();
        if (auto const* p = v.Get("updatedByHostId")) out.updatedByHostId = p->AsString();
        if (auto const* p = v.Get("updatedAtMs")) out.updatedAtMs = p->AsInt64();
        if (auto const* adj = v.Get("adjacency"); adj && adj->IsObject())
        {
            if (auto const* p = adj->Get("anchorHostId")) out.adjacency.anchorHostId = p->AsString();
            if (auto const* p = adj->Get("anchorDisplayKey")) out.adjacency.anchorDisplayKey = p->AsString();
            if (auto const* p = adj->Get("peerHostId")) out.adjacency.peerHostId = p->AsString();
            if (auto const* p = adj->Get("peerDisplayKey")) out.adjacency.peerDisplayKey = p->AsString();
            if (auto const* p = adj->Get("edgeOnAnchor")) out.adjacency.edgeOnAnchor = p->AsString("right");
            if (auto const* p = adj->Get("offsetMm")) out.adjacency.offsetMm = p->AsDouble(0.0);
        }
        return out;
    }

    inline std::optional<SharedPeerLayout> ParseSharedPeerLayout(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root) return std::nullopt;
        return ParseSharedPeerLayoutValue(*root);
    }

    // —— Section 3.3: Bidirectional DDC Relay (0x12 / 0x13) ——

    struct DdcRelayRequest
    {
        std::string requestId;
        std::string pnpId;
        uint32_t serialNumber{ 0 };
        std::string targetDisplayKey;
        uint8_t vcpCode{ 0x60 };
        uint8_t targetInputCode{ 0 };

        bool operator==(DdcRelayRequest const&) const = default;
    };

    struct DdcRelayAck
    {
        std::string requestId;
        bool ok{ false };
        std::string error;
        std::string matchedDisplayKey;

        bool operator==(DdcRelayAck const&) const = default;
    };

    inline std::string SerializeDdcRelayRequest(DdcRelayRequest const& req)
    {
        Json::Object obj;
        obj["requestId"] = req.requestId;
        obj["pnpId"] = req.pnpId;
        obj["serialNumber"] = static_cast<int64_t>(req.serialNumber);
        obj["targetDisplayKey"] = req.targetDisplayKey;
        obj["vcpCode"] = static_cast<int>(req.vcpCode);
        obj["targetInputCode"] = static_cast<int>(req.targetInputCode);
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::optional<DdcRelayRequest> ParseDdcRelayRequest(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        DdcRelayRequest req{};
        if (auto const* p = root->Get("requestId")) req.requestId = p->AsString();
        if (auto const* p = root->Get("pnpId")) req.pnpId = p->AsString();
        if (auto const* p = root->Get("serialNumber")) req.serialNumber = static_cast<uint32_t>(p->AsInt64());
        if (auto const* p = root->Get("targetDisplayKey")) req.targetDisplayKey = p->AsString();
        if (auto const* p = root->Get("vcpCode")) req.vcpCode = static_cast<uint8_t>(p->AsInt64(0x60));
        if (auto const* p = root->Get("targetInputCode")) req.targetInputCode = static_cast<uint8_t>(p->AsInt64());
        if (req.targetInputCode == 0) return std::nullopt;
        return req;
    }

    inline std::string SerializeDdcRelayAck(DdcRelayAck const& ack)
    {
        Json::Object obj;
        obj["requestId"] = ack.requestId;
        obj["ok"] = ack.ok;
        obj["error"] = ack.error;
        obj["matchedDisplayKey"] = ack.matchedDisplayKey;
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::optional<DdcRelayAck> ParseDdcRelayAck(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        DdcRelayAck ack{};
        if (auto const* p = root->Get("requestId")) ack.requestId = p->AsString();
        if (auto const* p = root->Get("ok")) ack.ok = p->AsBool();
        if (auto const* p = root->Get("error")) ack.error = p->AsString();
        if (auto const* p = root->Get("matchedDisplayKey")) ack.matchedDisplayKey = p->AsString();
        return ack;
    }

    // —— 实屏物理校准协议帧（0x14 CalibrationStateSync JSON & 0x15 CalibrationCursorSync 16B BE）——

    struct CalibrationStateSyncPayload
    {
        int v{ kProtocolVersion };
        uint32_t calibrationId{ 0 };
        bool active{ false };
        std::string initiatorHostId;
        std::string activeDriverHostId;
        int64_t tsMs{ 0 };
        std::string reason; // "user_start" | "user_commit" | "user_cancel" | "abort_safety"

        bool operator==(CalibrationStateSyncPayload const&) const = default;
    };

    inline std::string SerializeCalibrationStateSync(CalibrationStateSyncPayload const& pkt)
    {
        Json::Object obj;
        obj["v"] = pkt.v;
        obj["calibrationId"] = static_cast<int64_t>(pkt.calibrationId);
        obj["active"] = pkt.active;
        obj["initiatorHostId"] = pkt.initiatorHostId;
        obj["activeDriverHostId"] = pkt.activeDriverHostId;
        obj["tsMs"] = pkt.tsMs;
        obj["reason"] = pkt.reason;
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::optional<CalibrationStateSyncPayload> ParseCalibrationStateSync(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        auto const* calIdVal = root->Get("calibrationId");
        auto const* activeVal = root->Get("active");
        if (!calIdVal || !calIdVal->IsNumber() || !activeVal || !activeVal->IsBool())
        {
            return std::nullopt;
        }
        int64_t rawCalId = calIdVal->AsInt64(-1);
        if (rawCalId < 0 || rawCalId > static_cast<int64_t>(0xFFFFFFFFu))
        {
            return std::nullopt;
        }
        CalibrationStateSyncPayload out{};
        if (auto const* p = root->Get("v")) out.v = static_cast<int>(p->AsInt64(kProtocolVersion));
        out.calibrationId = static_cast<uint32_t>(rawCalId);
        out.active = activeVal->AsBool();
        if (auto const* p = root->Get("initiatorHostId")) out.initiatorHostId = p->AsString();
        if (auto const* p = root->Get("activeDriverHostId")) out.activeDriverHostId = p->AsString();
        if (auto const* p = root->Get("tsMs")) out.tsMs = p->AsInt64();
        if (auto const* p = root->Get("reason")) out.reason = p->AsString();
        return out;
    }

    inline constexpr size_t kCalibrationCursorSyncBytes = 16;
    inline constexpr uint8_t kCalibrationCursorFlagVisible = 0x01u;
    inline constexpr uint8_t kCalibrationCursorFlagDragging = 0x02u;

    // 0x15 CalibrationCursorSync（16B 大端二进制）：
    // [0..3: uint32_be calibrationId][4: uint8 flags (bit0=visible, bit1=dragging)][5..7: 0]
    // [8..11: float32_be cursorXMm][12..15: float32_be cursorYMm]
    struct CalibrationCursorSyncPayload
    {
        uint32_t calibrationId{ 0 };
        bool visible{ false };
        bool dragging{ false };
        float cursorXMm{ 0.0f };
        float cursorYMm{ 0.0f };

        uint8_t Flags() const noexcept
        {
            return static_cast<uint8_t>(
                (visible ? kCalibrationCursorFlagVisible : 0u)
                | (dragging ? kCalibrationCursorFlagDragging : 0u));
        }

        bool operator==(CalibrationCursorSyncPayload const&) const = default;
    };

    inline std::array<uint8_t, kCalibrationCursorSyncBytes> EncodeCalibrationCursorSync(
        CalibrationCursorSyncPayload const& pkt) noexcept
    {
        std::array<uint8_t, kCalibrationCursorSyncBytes> out{};
        WriteBe32(out.data() + 0, pkt.calibrationId);
        out[4] = pkt.Flags();
        out[5] = 0;
        out[6] = 0;
        out[7] = 0;
        uint32_t xBits = 0;
        uint32_t yBits = 0;
        static_assert(sizeof(float) == sizeof(uint32_t), "IEEE-754 float32 expected");
        std::memcpy(&xBits, &pkt.cursorXMm, sizeof(uint32_t));
        std::memcpy(&yBits, &pkt.cursorYMm, sizeof(uint32_t));
        WriteBe32(out.data() + 8, xBits);
        WriteBe32(out.data() + 12, yBits);
        return out;
    }

    inline std::optional<CalibrationCursorSyncPayload> DecodeCalibrationCursorSync(
        uint8_t const* data,
        size_t len) noexcept
    {
        if (!data || len != kCalibrationCursorSyncBytes)
        {
            return std::nullopt;
        }
        CalibrationCursorSyncPayload out{};
        out.calibrationId = ReadBe32(data + 0);
        uint8_t flags = data[4];
        out.visible = (flags & kCalibrationCursorFlagVisible) != 0u;
        out.dragging = (flags & kCalibrationCursorFlagDragging) != 0u;
        uint32_t xBits = ReadBe32(data + 8);
        uint32_t yBits = ReadBe32(data + 12);
        std::memcpy(&out.cursorXMm, &xBits, sizeof(float));
        std::memcpy(&out.cursorYMm, &yBits, sizeof(float));
        if (!std::isfinite(out.cursorXMm) || !std::isfinite(out.cursorYMm))
        {
            return std::nullopt;
        }
        return out;
    }

    inline std::optional<CalibrationCursorSyncPayload> DecodeCalibrationCursorSync(
        std::array<uint8_t, kCalibrationCursorSyncBytes> const& raw) noexcept
    {
        return DecodeCalibrationCursorSync(raw.data(), raw.size());
    }

    inline std::optional<CalibrationCursorSyncPayload> DecodeCalibrationCursorSync(
        std::vector<uint8_t> const& raw) noexcept
    {
        return DecodeCalibrationCursorSync(raw.data(), raw.size());
    }

    // DisplayIdentify (0x18) carries receiver keys, never GPUI handles or source changes.
    inline bool ValidDisplayIdentify(std::vector<DisplayIdentify::Target> const& targets)
    {
        if (targets.empty() || targets.size() > DisplayIdentify::kMaxTargets) return false;
        std::unordered_set<std::string_view> keys;
        std::unordered_set<uint32_t> numbers;
        for (auto const& target : targets)
        {
            if (!DisplayIdentify::ValidText(target.displayKey, 512u)
                || !DisplayIdentify::ValidText(target.name, 256u)
                || !target.number || target.number > DisplayIdentify::kMaxTargets
                || !keys.insert(target.displayKey).second || !numbers.insert(target.number).second)
                return false;
        }
        return true;
    }

    inline std::optional<std::string> SerializeDisplayIdentify(std::vector<DisplayIdentify::Target> const& targets)
    {
        if (!ValidDisplayIdentify(targets)) return std::nullopt;
        Json::Array list;
        for (auto const& target : targets)
        {
            list.emplace_back(Json::Object{
                {"displayKey", target.displayKey}, {"number", static_cast<int>(target.number)}, {"name", target.name}
            });
        }
        return Json::Stringify(Json::Object{{"targets", std::move(list)}});
    }

    inline std::optional<std::vector<DisplayIdentify::Target>> ParseDisplayIdentify(std::string_view json)
    {
        if (json.empty() || json.size() > DisplayIdentify::kMaxPayload) return std::nullopt;
        auto root = Json::Parser(json, true).Parse();
        if (!root || !root->IsObject() || root->AsObject()->size() != 1u) return std::nullopt;
        auto const* field = root->Get("targets");
        auto const* list = field ? field->AsArray() : nullptr;
        if (!list || list->empty() || list->size() > DisplayIdentify::kMaxTargets) return std::nullopt;
        std::vector<DisplayIdentify::Target> targets;
        for (auto const& item : *list)
        {
            if (!item.IsObject() || item.AsObject()->size() != 3u) return std::nullopt;
            auto const* key = item.Get("displayKey");
            auto const* number = item.Get("number");
            auto const* name = item.Get("name");
            if (!key || !key->IsString() || !name || !name->IsString() || !number || !number->IsInt()
                || number->AsInt64() < 1 || number->AsInt64() > DisplayIdentify::kMaxTargets)
                return std::nullopt;
            targets.push_back({key->AsString(), static_cast<uint32_t>(number->AsInt64()), name->AsString()});
        }
        if (!ValidDisplayIdentify(targets)) return std::nullopt;
        return targets;
    }

    // —— 跨机显示亮度步进与 HUD 协议（0x16 DisplayBrightnessStep / 0x17 DisplayBrightnessHud）——

    struct DisplayBrightnessStep
    {
        std::string senderHostId;
        int direction{ 0 }; // -1 | 0 | +1
        bool isRepeat{ false };
        bool released{ false };
        std::string targetDisplayKey; // 空串表示省略，由接收端按实时光标屏幕命中
        std::string physicalGroupId;  // 空串表示省略
        std::optional<int> targetPercent; // 0..100；无值时省略
        bool relayExecutionOnly{ false }; // true 表示仅借对端执行背光写入，对端不弹 HUD

        bool operator==(DisplayBrightnessStep const&) const = default;
    };

    struct DisplayBrightnessHud
    {
        std::string senderHostId;
        std::string targetDisplayKey;
        std::string physicalGroupId;
        std::string monitorName;
        int percent{ 0 }; // 0..100
        std::optional<int> holdRemainingSec;
        std::optional<double> holdProgress;

        bool operator==(DisplayBrightnessHud const&) const = default;
    };

    inline std::string SerializeDisplayBrightnessStep(DisplayBrightnessStep const& step)
    {
        Json::Object obj;
        obj["senderHostId"] = step.senderHostId;
        obj["direction"] = std::clamp(step.direction, -1, 1);
        obj["isRepeat"] = step.isRepeat;
        obj["released"] = step.released;
        if (!step.targetDisplayKey.empty())
        {
            obj["targetDisplayKey"] = step.targetDisplayKey;
        }
        if (!step.physicalGroupId.empty())
        {
            obj["physicalGroupId"] = step.physicalGroupId;
        }
        if (step.targetPercent.has_value() && *step.targetPercent >= 0)
        {
            obj["targetPercent"] = std::clamp(*step.targetPercent, 0, 100);
        }
        obj["relayExecutionOnly"] = step.relayExecutionOnly;
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::optional<DisplayBrightnessStep> ParseDisplayBrightnessStep(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        DisplayBrightnessStep out{};
        if (auto const* p = root->Get("senderHostId"); p && p->IsString())
        {
            out.senderHostId = p->AsString();
        }
        if (auto const* p = root->Get("direction"); p && p->IsNumber())
        {
            out.direction = static_cast<int>(std::clamp<int64_t>(p->AsInt64(0), -1, 1));
        }
        if (auto const* p = root->Get("isRepeat"); p && p->IsBool())
        {
            out.isRepeat = p->AsBool(false);
        }
        if (auto const* p = root->Get("released"); p && p->IsBool())
        {
            out.released = p->AsBool(false);
        }
        if (auto const* p = root->Get("targetDisplayKey"); p && p->IsString())
        {
            out.targetDisplayKey = p->AsString();
        }
        if (auto const* p = root->Get("physicalGroupId"); p && p->IsString())
        {
            out.physicalGroupId = p->AsString();
        }
        if (auto const* p = root->Get("targetPercent"); p && !p->IsNull() && p->IsNumber())
        {
            int64_t const pct = p->AsInt64(-1);
            if (pct >= 0)
            {
                out.targetPercent = static_cast<int>(std::clamp<int64_t>(pct, 0, 100));
            }
        }
        if (auto const* p = root->Get("relayExecutionOnly"); p && p->IsBool())
        {
            out.relayExecutionOnly = p->AsBool(false);
        }
        return out;
    }

    inline std::string SerializeDisplayBrightnessHud(DisplayBrightnessHud const& hud)
    {
        Json::Object obj;
        obj["senderHostId"] = hud.senderHostId;
        obj["targetDisplayKey"] = hud.targetDisplayKey;
        if (!hud.physicalGroupId.empty())
        {
            obj["physicalGroupId"] = hud.physicalGroupId;
        }
        obj["monitorName"] = hud.monitorName;
        obj["percent"] = std::clamp(hud.percent, 0, 100);
        if (hud.holdRemainingSec.has_value())
        {
            obj["holdRemainingSec"] = (std::max)(0, *hud.holdRemainingSec);
        }
        if (hud.holdProgress.has_value() && std::isfinite(*hud.holdProgress))
        {
            obj["holdProgress"] = std::clamp(*hud.holdProgress, 0.0, 1.0);
        }
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::optional<DisplayBrightnessHud> ParseDisplayBrightnessHud(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        DisplayBrightnessHud out{};
        if (auto const* p = root->Get("senderHostId"); p && p->IsString())
        {
            out.senderHostId = p->AsString();
        }
        if (auto const* p = root->Get("targetDisplayKey"); p && p->IsString())
        {
            out.targetDisplayKey = p->AsString();
        }
        if (auto const* p = root->Get("physicalGroupId"); p && p->IsString())
        {
            out.physicalGroupId = p->AsString();
        }
        if (auto const* p = root->Get("monitorName"); p && p->IsString())
        {
            out.monitorName = p->AsString();
        }
        if (auto const* p = root->Get("percent"); p && p->IsNumber())
        {
            out.percent = static_cast<int>(std::clamp<int64_t>(p->AsInt64(0), 0, 100));
        }
        if (auto const* p = root->Get("holdRemainingSec"); p && !p->IsNull() && p->IsNumber())
        {
            out.holdRemainingSec = static_cast<int>((std::max<int64_t>)(0, p->AsInt64(0)));
        }
        if (auto const* p = root->Get("holdProgress"); p && !p->IsNull() && p->IsNumber())
        {
            double const prog = p->AsDouble(0.0);
            if (std::isfinite(prog))
            {
                out.holdProgress = std::clamp(prog, 0.0, 1.0);
            }
        }
        return out;
    }

    // —— 心跳包 JSON（0x01 / 0x02，含时钟校准 echoTsMs 与 Symmetric KVM v2 可选微秒时标字段）——

    inline constexpr int kKvmSymmetricProtocolVersion = 2;

    struct HeartbeatPingPacket
    {
        int64_t tsMs{ 0 };
        std::optional<int> kvmSymVer;
        std::optional<int64_t> t1MonoUs;

        bool operator==(HeartbeatPingPacket const&) const = default;
    };

    struct HeartbeatPongPacket
    {
        int64_t tsMs{ 0 };
        int64_t echoTsMs{ 0 };
        std::optional<int> kvmSymVer;
        std::optional<int64_t> t1MonoUs;
        std::optional<int64_t> t2MonoUs;
        std::optional<int64_t> t3MonoUs;

        bool operator==(HeartbeatPongPacket const&) const = default;
    };

    inline std::string SerializeHeartbeat(
        int64_t tsMs,
        std::optional<int> kvmSymVer = std::nullopt,
        std::optional<int64_t> t1MonoUs = std::nullopt)
    {
        Json::Object obj;
        obj["tsMs"] = tsMs;
        if (kvmSymVer.has_value()) obj["kvmSymVer"] = *kvmSymVer;
        if (t1MonoUs.has_value()) obj["t1MonoUs"] = *t1MonoUs;
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::string SerializeHeartbeatPing(HeartbeatPingPacket const& pkt)
    {
        return SerializeHeartbeat(pkt.tsMs, pkt.kvmSymVer, pkt.t1MonoUs);
    }

    inline std::string SerializeHeartbeatPong(
        int64_t tsMs,
        int64_t echoTsMs,
        std::optional<int> kvmSymVer = std::nullopt,
        std::optional<int64_t> t1MonoUs = std::nullopt,
        std::optional<int64_t> t2MonoUs = std::nullopt,
        std::optional<int64_t> t3MonoUs = std::nullopt)
    {
        Json::Object obj;
        obj["tsMs"] = tsMs;
        obj["echoTsMs"] = echoTsMs;
        if (kvmSymVer.has_value()) obj["kvmSymVer"] = *kvmSymVer;
        if (t1MonoUs.has_value()) obj["t1MonoUs"] = *t1MonoUs;
        if (t2MonoUs.has_value()) obj["t2MonoUs"] = *t2MonoUs;
        if (t3MonoUs.has_value()) obj["t3MonoUs"] = *t3MonoUs;
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::string SerializeHeartbeatPong(HeartbeatPongPacket const& pkt)
    {
        return SerializeHeartbeatPong(pkt.tsMs, pkt.echoTsMs, pkt.kvmSymVer, pkt.t1MonoUs, pkt.t2MonoUs, pkt.t3MonoUs);
    }

    inline std::optional<int64_t> ParseHeartbeatTsMs(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        if (auto const* p = root->Get("tsMs")) return p->AsInt64();
        return std::nullopt;
    }

    inline std::optional<HeartbeatPingPacket> ParseHeartbeatPing(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        auto const* ts = root->Get("tsMs");
        if (!ts || !ts->IsNumber()) return std::nullopt;
        HeartbeatPingPacket out{};
        out.tsMs = ts->AsInt64();
        if (auto const* p = root->Get("kvmSymVer"); p && p->IsNumber()) out.kvmSymVer = static_cast<int>(p->AsInt64());
        if (auto const* p = root->Get("t1MonoUs"); p && p->IsNumber()) out.t1MonoUs = p->AsInt64();
        return out;
    }

    inline std::optional<HeartbeatPongPacket> ParseHeartbeatPong(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        auto const* ts = root->Get("tsMs");
        if (!ts) return std::nullopt;
        HeartbeatPongPacket out{};
        out.tsMs = ts->AsInt64();
        if (auto const* echo = root->Get("echoTsMs")) out.echoTsMs = echo->AsInt64();
        if (auto const* p = root->Get("kvmSymVer"); p && p->IsNumber()) out.kvmSymVer = static_cast<int>(p->AsInt64());
        if (auto const* p = root->Get("t1MonoUs"); p && p->IsNumber()) out.t1MonoUs = p->AsInt64();
        if (auto const* p = root->Get("t2MonoUs"); p && p->IsNumber()) out.t2MonoUs = p->AsInt64();
        if (auto const* p = root->Get("t3MonoUs"); p && p->IsNumber()) out.t3MonoUs = p->AsInt64();
        return out;
    }

    // —— 0x35 KvmClockSync 定长 25 字节大端二进制乒乓时钟校准协议与纯 C++20 PeerClockSync ——

    inline constexpr size_t kKvmClockSyncBytes = 25;
    inline constexpr uint8_t kKvmClockSyncKindPing = 0x00u;
    inline constexpr uint8_t kKvmClockSyncKindPong = 0x01u;

    // 0x35 KvmClockSync 精确字节布局（25B Big-Endian）：
    // [0: uint8 kind (0=Ping, 1=Pong)][1..8: int64_be t1MonoUs]
    // [9..16: int64_be t2MonoUs][17..24: int64_be t3MonoUs]
    struct KvmClockSyncPacket
    {
        uint8_t kind{ kKvmClockSyncKindPing };
        int64_t t1MonoUs{ 0 };
        int64_t t2MonoUs{ 0 };
        int64_t t3MonoUs{ 0 };

        bool IsPing() const noexcept { return kind == kKvmClockSyncKindPing; }
        bool IsPong() const noexcept { return kind == kKvmClockSyncKindPong; }

        bool operator==(KvmClockSyncPacket const&) const = default;
    };

    inline std::array<uint8_t, kKvmClockSyncBytes> EncodeKvmClockSync(
        KvmClockSyncPacket const& pkt) noexcept
    {
        std::array<uint8_t, kKvmClockSyncBytes> out{};
        out[0] = pkt.kind;
        WriteBeInt64(out.data() + 1, pkt.t1MonoUs);
        WriteBeInt64(out.data() + 9, pkt.t2MonoUs);
        WriteBeInt64(out.data() + 17, pkt.t3MonoUs);
        return out;
    }

    inline std::optional<KvmClockSyncPacket> DecodeKvmClockSync(
        uint8_t const* data,
        size_t len) noexcept
    {
        if (!data || len != kKvmClockSyncBytes)
        {
            return std::nullopt;
        }
        uint8_t const kind = data[0];
        if (kind != kKvmClockSyncKindPing && kind != kKvmClockSyncKindPong)
        {
            return std::nullopt;
        }
        KvmClockSyncPacket out{};
        out.kind = kind;
        out.t1MonoUs = ReadBeInt64(data + 1);
        out.t2MonoUs = ReadBeInt64(data + 9);
        out.t3MonoUs = ReadBeInt64(data + 17);
        return out;
    }

    inline std::optional<KvmClockSyncPacket> DecodeKvmClockSync(
        std::array<uint8_t, kKvmClockSyncBytes> const& raw) noexcept
    {
        return DecodeKvmClockSync(raw.data(), raw.size());
    }

    inline std::optional<KvmClockSyncPacket> DecodeKvmClockSync(
        std::vector<uint8_t> const& raw) noexcept
    {
        return DecodeKvmClockSync(raw.data(), raw.size());
    }

    // 跨平台单调硬件微秒时钟（_WIN32 使用缓存 QPF 商余拆分防 64 位溢出；非 _WIN32 使用 steady_clock）
    inline int64_t MonotonicNowUs() noexcept
    {
#ifdef _WIN32
        static int64_t const qpf = []() noexcept -> int64_t {
            LARGE_INTEGER freq{};
            if (::QueryPerformanceFrequency(&freq) && freq.QuadPart > 0)
            {
                return static_cast<int64_t>(freq.QuadPart);
            }
            return 1'000'000LL;
        }();
        LARGE_INTEGER qpc{};
        ::QueryPerformanceCounter(&qpc);
        int64_t const ticks = static_cast<int64_t>(qpc.QuadPart);
        int64_t const sec = ticks / qpf;
        int64_t const rem = ticks % qpf;
        return sec * 1'000'000LL + (rem * 1'000'000LL) / qpf;
#else
        return static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
#endif
    }

    // 微秒级 16 样本最低 RTT 乒乓时钟校准器（零堆分配，严格对齐 SYMMETRIC_KVM_SPEC §2.2）
    class PeerClockSync
    {
    public:
        static constexpr size_t kWindowCapacity = 16;
        static constexpr int64_t kMinEpsilonUs = 250LL;
        static constexpr int64_t kMaxEpsilonUs = 4'000LL;
        static constexpr int64_t kBootstrapEpsilonUs = 2'000LL;
        static constexpr int64_t kMaxNormalRttUs = 200'000LL;
        static constexpr int64_t kMaxBootstrapRttUs = 500'000LL;

        struct Sample
        {
            int64_t rttUs{ 0 };
            int64_t offsetUs{ 0 };
            uint64_t arrivalSeq{ 0 };

            bool operator==(Sample const&) const = default;
        };

        bool IsSynchronized() const noexcept { return m_isSynchronized; }
        int64_t MinRttUs() const noexcept { return m_minRttUs; }
        int64_t PeerMinusLocalOffsetUs() const noexcept { return m_peerMinusLocalOffsetUs; }
        size_t SampleCount() const noexcept { return m_count; }

        int64_t EpsilonUs() const noexcept
        {
            if (!m_isSynchronized)
            {
                return kBootstrapEpsilonUs;
            }
            return std::clamp<int64_t>(m_minRttUs / 2LL, kMinEpsilonUs, kMaxEpsilonUs);
        }

        int64_t MotionLeaseRaceWindowUs() const noexcept
        {
            return std::clamp<int64_t>(m_minRttUs + 4'000LL, 6'000LL, 60'000LL);
        }

        int64_t KeyMergeHoldWindowUs() const noexcept
        {
            return std::clamp<int64_t>(m_minRttUs / 2LL + 1'500LL, 2'000LL, 8'000LL);
        }

        bool RecordPong(
            int64_t t1MonoUs,
            int64_t t2MonoUs,
            int64_t t3MonoUs,
            int64_t t4MonoUs) noexcept
        {
            int64_t const responderHoldUs = t3MonoUs - t2MonoUs;
            if (responderHoldUs < 0)
            {
                return false;
            }
            int64_t const totalElapsedUs = t4MonoUs - t1MonoUs;
            int64_t const rttUs = totalElapsedUs - responderHoldUs;
            if (rttUs < 0)
            {
                return false;
            }
            int64_t const maxAllowedRttUs = (m_count == 0) ? kMaxBootstrapRttUs : kMaxNormalRttUs;
            if (rttUs > maxAllowedRttUs)
            {
                return false;
            }

            // 溢出安全精确向下取整均值：floor(((t2 - t1) + (t3 - t4)) / 2)
            int64_t const d1 = t2MonoUs - t1MonoUs;
            int64_t const d2 = t3MonoUs - t4MonoUs;
            int64_t const offsetUs = (d1 & d2) + ((d1 ^ d2) >> 1);

            m_samples[m_writeIdx] = Sample{ rttUs, offsetUs, ++m_nextArrivalSeq };
            m_writeIdx = (m_writeIdx + 1u) % kWindowCapacity;
            if (m_count < kWindowCapacity)
            {
                ++m_count;
            }

            Sample best = m_samples[0];
            for (size_t i = 1; i < m_count; ++i)
            {
                Sample const& s = m_samples[i];
                if (s.rttUs < best.rttUs || (s.rttUs == best.rttUs && s.arrivalSeq > best.arrivalSeq))
                {
                    best = s;
                }
            }
            m_minRttUs = best.rttUs;
            m_peerMinusLocalOffsetUs = best.offsetUs;
            m_isSynchronized = true;
            return true;
        }

        static bool IsLocalCanonicalTimelineAnchor(
            std::string_view localOs,
            std::optional<std::string_view> peerOs,
            std::string_view localHostId,
            std::string_view peerHostId) noexcept
        {
            auto normOs = [](std::string_view raw) noexcept -> int {
                // 1 = macos, 2 = windows, 0 = other
                if (raw.size() == 5 || raw.size() == 3 || raw.size() == 6 || raw.size() == 7)
                {
                    auto eqCi = [](std::string_view a, std::string_view b) noexcept -> bool {
                        if (a.size() != b.size()) return false;
                        for (size_t i = 0; i < a.size(); ++i)
                        {
                            char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
                            char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
                            if (ca != cb) return false;
                        }
                        return true;
                    };
                    if (eqCi(raw, "macos") || eqCi(raw, "mac") || eqCi(raw, "darwin")) return 1;
                    if (eqCi(raw, "windows") || eqCi(raw, "win") || eqCi(raw, "win32")) return 2;
                }
                return 0;
            };

            int const locOs = normOs(localOs);
            int const prOs = peerOs.has_value() ? normOs(*peerOs) : 0;
            if (locOs != 0 && prOs != 0 && locOs != prOs)
            {
                if (locOs == 1) return true;  // 异构配对：Mac 固定为权威基准轴
                if (prOs == 1) return false;
            }
            // 同构配对（或未知对端 OS）：按归一化小写 hostId 字典序较小者为权威基准轴
            size_t const minLen = (std::min)(localHostId.size(), peerHostId.size());
            for (size_t i = 0; i < minLen; ++i)
            {
                unsigned char ca = static_cast<unsigned char>(localHostId[i]);
                unsigned char cb = static_cast<unsigned char>(peerHostId[i]);
                if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
                if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
                if (ca != cb) return ca < cb;
            }
            return localHostId.size() <= peerHostId.size();
        }

        int64_t LocalToUnifiedUs(
            int64_t localMonoUs,
            std::string_view localOs,
            std::optional<std::string_view> peerOs,
            std::string_view localHostId,
            std::string_view peerHostId) const noexcept
        {
            if (IsLocalCanonicalTimelineAnchor(localOs, peerOs, localHostId, peerHostId))
            {
                return localMonoUs;
            }
            return localMonoUs + m_peerMinusLocalOffsetUs;
        }

        int64_t PeerRawToUnifiedUs(
            int64_t peerRawMonoUs,
            std::string_view localOs,
            std::optional<std::string_view> peerOs,
            std::string_view localHostId,
            std::string_view peerHostId) const noexcept
        {
            if (IsLocalCanonicalTimelineAnchor(localOs, peerOs, localHostId, peerHostId))
            {
                return peerRawMonoUs - m_peerMinusLocalOffsetUs;
            }
            return peerRawMonoUs;
        }

        void Reset() noexcept
        {
            m_samples = {};
            m_writeIdx = 0;
            m_count = 0;
            m_nextArrivalSeq = 0;
            m_isSynchronized = false;
            m_minRttUs = 4'000LL;
            m_peerMinusLocalOffsetUs = 0;
        }

        bool operator==(PeerClockSync const&) const = default;

    private:
        std::array<Sample, kWindowCapacity> m_samples{};
        size_t m_writeIdx{ 0 };
        size_t m_count{ 0 };
        uint64_t m_nextArrivalSeq{ 0 };
        bool m_isSynchronized{ false };
        int64_t m_minRttUs{ 4'000LL };
        int64_t m_peerMinusLocalOffsetUs{ 0 };
    };

    // —— 本地持久化配置结构（Config.h/.cpp 读写，兼容 v1/v2 JSON）——

    struct TrustedPeerRecord
    {
        std::string peerHostId;
        std::string peerHostName;
        std::string peerOs;
        int64_t pairedAtMs{ 0 };
        std::string peerIdPubHex; // 可选兼容旧版字段（v2 默认 ""）

        bool IsValid() const noexcept
        {
            return !peerHostId.empty();
        }

        bool operator==(TrustedPeerRecord const&) const = default;
    };

    namespace DisplayConstantsDetail
    {
        inline double Round1(double v) noexcept
        {
            double const r = std::round(v * 10.0) / 10.0;
            return (r == 0.0) ? 0.0 : r;
        }

        inline bool HasValidSize(double w, double h) noexcept
        {
            return std::isfinite(w) && std::isfinite(h) && w > 0.0 && h > 0.0;
        }

        inline bool HasDimPair(int a, int b) noexcept { return a > 0 && b > 0; }

        // 第 2 层字段随旋转奇偶性自动转置（只转置完整的 (w, h) 对；旋转未设置时不动）。
        inline void TransposeLayer2ToRotation(UnifiedDisplayOriginMm& o, int rot) noexcept
        {
            if (rot < 0) return;
            if (HasDimPair(o.logicalWidth, o.logicalHeight))
            {
                auto const [w, h] = AlignDimensionsToRotation(o.logicalWidth, o.logicalHeight, rot);
                o.logicalWidth = w;
                o.logicalHeight = h;
            }
            if (HasDimPair(o.pixelWidth, o.pixelHeight))
            {
                auto const [w, h] = AlignDimensionsToRotation(o.pixelWidth, o.pixelHeight, rot);
                o.pixelWidth = w;
                o.pixelHeight = h;
            }
        }

        // 仅回填 dst 缺失的第 2 层字段；被携带的 (w, h) 对按 rot 的奇偶性转置。
        inline void CarryMissingLayer2(UnifiedDisplayOriginMm& dst, UnifiedDisplayOriginMm const& src, int rot) noexcept
        {
            if (!HasDimPair(dst.logicalWidth, dst.logicalHeight) && HasDimPair(src.logicalWidth, src.logicalHeight))
            {
                auto const [w, h] = AlignDimensionsToRotation(src.logicalWidth, src.logicalHeight, rot);
                dst.logicalWidth = w;
                dst.logicalHeight = h;
            }
            if (!HasDimPair(dst.pixelWidth, dst.pixelHeight) && HasDimPair(src.pixelWidth, src.pixelHeight))
            {
                auto const [w, h] = AlignDimensionsToRotation(src.pixelWidth, src.pixelHeight, rot);
                dst.pixelWidth = w;
                dst.pixelHeight = h;
            }
            if (dst.preferHiDPI < 0 && src.preferHiDPI >= 0) dst.preferHiDPI = src.preferHiDPI != 0 ? 1 : 0;
            if (dst.refreshRateHz <= 0 && src.refreshRateHz > 0) dst.refreshRateHz = src.refreshRateHz;
        }

        // 把调用方提供的模式托管覆盖到 o（仅覆盖有效字段），随后按 rot 对齐奇偶性。
        inline void ApplyModeHint(UnifiedDisplayOriginMm& o, DisplayModeCustody const& h, int rot) noexcept
        {
            if (HasDimPair(h.logicalWidth, h.logicalHeight))
            {
                o.logicalWidth = h.logicalWidth;
                o.logicalHeight = h.logicalHeight;
            }
            if (HasDimPair(h.pixelWidth, h.pixelHeight))
            {
                o.pixelWidth = h.pixelWidth;
                o.pixelHeight = h.pixelHeight;
            }
            if (h.preferHiDPI >= 0) o.preferHiDPI = h.preferHiDPI != 0 ? 1 : 0;
            if (h.refreshRateHz > 0) o.refreshRateHz = h.refreshRateHz;
            TransposeLayer2ToRotation(o, rot);
        }

        inline DisplayModeCustody const* FindModeHint(
            std::unordered_map<std::string, DisplayModeCustody> const* hints, std::string const& key) noexcept
        {
            if (hints == nullptr) return nullptr;
            auto it = hints->find(key);
            return it == hints->end() ? nullptr : &it->second;
        }

        // 把 sib 按锚点（权威）旋转 / 物理尺寸 / 中心对齐；保留 sib 独立的第 2 层字段（仅转置奇偶性）。
        // anchorW/H 为锚点已定向的物理尺寸（无效 = 0）。
        inline void AlignSiblingToAnchor(
            UnifiedDisplayOriginMm& sib, double anchorX, double anchorY, double anchorW, double anchorH,
            int anchorRot, int64_t stamp) noexcept
        {
            if (anchorRot >= 0) sib.rotationDegrees = NormalizeRotationDegrees(anchorRot);
            int const rot = sib.rotationDegrees;
            if (HasValidSize(sib.widthMm, sib.heightMm))
            {
                auto const [w, h] = AlignPhysicalSizeToRotation(sib.widthMm, sib.heightMm, rot);
                sib.widthMm = w;
                sib.heightMm = h;
            }
            else if (HasValidSize(anchorW, anchorH))
            {
                auto const [w, h] = AlignPhysicalSizeToRotation(anchorW, anchorH, rot);
                sib.widthMm = w;
                sib.heightMm = h;
            }
            if (HasValidSize(anchorW, anchorH) && HasValidSize(sib.widthMm, sib.heightMm))
            {
                sib.xMm = Round1(anchorX + (anchorW - sib.widthMm) * 0.5);
                sib.yMm = Round1(anchorY + (anchorH - sib.heightMm) * 0.5);
            }
            else
            {
                sib.xMm = anchorX;
                sib.yMm = anchorY;
            }
            if (stamp > 0) sib.updatedAtMs = stamp;
            TransposeLayer2ToRotation(sib, rot);
        }

        inline PhysicalMergedGroup const* FindGroupContainingEndpoint(
            PhysicalTopologyConfig const* topology,
            std::string_view hostId,
            std::string_view displayKey)
        {
            if (topology == nullptr || topology->mergedGroups.empty()) return nullptr;
            std::string ep;
            ep.reserve(hostId.size() + 1 + displayKey.size());
            ep.append(hostId);
            ep.push_back('|');
            ep.append(displayKey);
            for (auto const& g : topology->mergedGroups)
            {
                if (std::find(g.endpointKeys.begin(), g.endpointKeys.end(), ep) != g.endpointKeys.end())
                {
                    return &g;
                }
            }
            return nullptr;
        }

        // 拆分 "hostId|displayKey" 端点键并转换为 "hostId#displayKey" 记忆键；非法端点返回空串。
        inline std::string EndpointToOriginKey(std::string const& endpoint)
        {
            if (IsInvalidEndpointKey(endpoint)) return {};
            size_t const sep = endpoint.find('|');
            return MakeRememberedDisplayOriginKey(
                std::string_view(endpoint.data(), sep),
                std::string_view(endpoint.data() + sep + 1, endpoint.size() - sep - 1));
        }

        inline PhysicalTopologyConfig const* PickTopology(
            UnifiedWorkspaceLayout const& layout,
            PhysicalTopologyConfig const* fallbackTopology) noexcept
        {
            if (layout.physicalTopology.has_value() && !layout.physicalTopology->IsEmpty())
            {
                return &(*layout.physicalTopology);
            }
            if (fallbackTopology != nullptr && !fallbackTopology->IsEmpty())
            {
                return fallbackTopology;
            }
            return nullptr;
        }

        // LRU 淘汰：保护 protectedKeys（活跃屏及其合并组兄弟），其余按 updatedAtMs 新→旧保留。
        inline void CapRememberedOrigins(
            std::unordered_map<std::string, UnifiedDisplayOriginMm>& origins,
            std::unordered_set<std::string> const& protectedKeys)
        {
            if (origins.size() <= kMaxRememberedDisplayOrigins) return;
            std::vector<std::pair<std::string, int64_t>> ranked;
            ranked.reserve(origins.size());
            for (auto const& [k, v] : origins)
            {
                ranked.emplace_back(k, v.updatedAtMs > 0 ? v.updatedAtMs : 0);
            }
            std::sort(ranked.begin(), ranked.end(), [&](auto const& a, auto const& b) {
                bool const aProt = protectedKeys.find(a.first) != protectedKeys.end();
                bool const bProt = protectedKeys.find(b.first) != protectedKeys.end();
                if (aProt != bProt) return aProt;
                if (a.second != b.second) return a.second > b.second;
                return a.first < b.first;
            });
            for (size_t i = kMaxRememberedDisplayOrigins; i < ranked.size(); ++i)
            {
                origins.erase(ranked[i].first);
            }
        }
    } // namespace DisplayConstantsDetail

    // 按 key 逐条 LWW 合并权威物理常量（对端 / 持久化 canonicalOrigins）。
    // - 本地缺失该 key 或 incoming.updatedAtMs 更新：接受 incoming（incoming 未提供的可选尺寸/旋转沿用本地）。
    // - 时间戳相等：仅回填本地缺失的 rotationDegrees / widthMm / heightMm，绝不移动本地 (xMm, yMm)。
    // 返回是否发生任何修改。physicalTopology 预留给后续按合并组联动校验，当前不影响结果。
    inline bool MergeCanonicalDisplayOrigins(
        std::unordered_map<std::string, UnifiedDisplayOriginMm>& localOrigins,
        std::unordered_map<std::string, UnifiedDisplayOriginMm> const& incoming,
        PhysicalTopologyConfig const* physicalTopology = nullptr)
    {
        bool const mayNeedCap = (localOrigins.size() + incoming.size()) > kMaxRememberedDisplayOrigins;
        std::unordered_map<std::string, UnifiedDisplayOriginMm> snapshotBefore;
        if (mayNeedCap)
        {
            snapshotBefore = localOrigins;
        }
        bool changed = false;
        for (auto it = localOrigins.begin(); it != localOrigins.end(); )
        {
            if (IsInvalidRememberedDisplayOriginKey(it->first))
            {
                it = localOrigins.erase(it);
                changed = true;
            }
            else
            {
                ++it;
            }
        }
        for (auto const& [key, inc] : incoming)
        {
            if (IsInvalidRememberedDisplayOriginKey(key) || !std::isfinite(inc.xMm) || !std::isfinite(inc.yMm)) continue;
            UnifiedDisplayOriginMm cand = inc;
            cand.rotationDegrees = NormalizeOptionalRotationDegrees(inc.rotationDegrees);
            if (!DisplayConstantsDetail::HasValidSize(cand.widthMm, cand.heightMm))
            {
                // 单边无效视为未提供尺寸
                if (!(std::isfinite(cand.widthMm) && cand.widthMm > 0.0)) cand.widthMm = 0.0;
                if (!(std::isfinite(cand.heightMm) && cand.heightMm > 0.0)) cand.heightMm = 0.0;
            }
            auto it = localOrigins.find(key);
            if (it == localOrigins.end())
            {
                localOrigins[key] = cand;
                changed = true;
                continue;
            }
            auto& local = it->second;
            if (cand.updatedAtMs > local.updatedAtMs)
            {
                UnifiedDisplayOriginMm next = cand;
                if (!DisplayConstantsDetail::HasValidSize(next.widthMm, next.heightMm)
                    && DisplayConstantsDetail::HasValidSize(local.widthMm, local.heightMm))
                {
                    next.widthMm = local.widthMm;
                    next.heightMm = local.heightMm;
                }
                if (next.rotationDegrees < 0 && local.rotationDegrees >= 0)
                {
                    next.rotationDegrees = NormalizeRotationDegrees(local.rotationDegrees);
                }
                // 第 2 层：incoming 未提供的字段沿用本地，并把沿用的 (w, h) 对转置到 incoming 获胜旋转的奇偶性。
                DisplayConstantsDetail::CarryMissingLayer2(next, local, next.rotationDegrees);
                if (!(next == local))
                {
                    local = next;
                    changed = true;
                }
                continue;
            }
            if (cand.updatedAtMs == local.updatedAtMs)
            {
                if (local.rotationDegrees < 0 && cand.rotationDegrees >= 0)
                {
                    local.rotationDegrees = cand.rotationDegrees;
                    changed = true;
                }
                if (!DisplayConstantsDetail::HasValidSize(local.widthMm, local.heightMm)
                    && DisplayConstantsDetail::HasValidSize(cand.widthMm, cand.heightMm))
                {
                    local.widthMm = cand.widthMm;
                    local.heightMm = cand.heightMm;
                    changed = true;
                }
                {
                    UnifiedDisplayOriginMm const before = local;
                    DisplayConstantsDetail::CarryMissingLayer2(local, cand, local.rotationDegrees);
                    if (!(before == local)) changed = true;
                }
            }
        }
        // 合并组物理联动：每组取 updatedAtMs 最新的端点为锚点，把更旧的兄弟对齐到锚点的旋转 / 物理尺寸奇偶 / 中心，
        // 并保留兄弟独立的第 2 层字段（仅转置奇偶性）。
        if (physicalTopology != nullptr)
        {
            for (auto const& g : physicalTopology->mergedGroups)
            {
                std::vector<std::string> keys;
                keys.reserve(g.endpointKeys.size());
                for (auto const& ep : g.endpointKeys)
                {
                    std::string const ok = DisplayConstantsDetail::EndpointToOriginKey(ep);
                    if (ok.empty() || localOrigins.find(ok) == localOrigins.end()) continue;
                    if (std::find(keys.begin(), keys.end(), ok) == keys.end()) keys.push_back(ok);
                }
                if (keys.size() < 2) continue;
                std::sort(keys.begin(), keys.end());
                std::string anchorKey;
                int64_t anchorStamp = 0;
                for (auto const& k : keys)
                {
                    int64_t const ts = localOrigins[k].updatedAtMs;
                    if (ts > anchorStamp)
                    {
                        anchorStamp = ts;
                        anchorKey = k;
                    }
                }
                if (anchorKey.empty()) continue;
                UnifiedDisplayOriginMm const anchor = localOrigins[anchorKey];
                if (!std::isfinite(anchor.xMm) || !std::isfinite(anchor.yMm)) continue;
                for (auto const& k : keys)
                {
                    if (k == anchorKey) continue;
                    auto& sib = localOrigins[k];
                    if (sib.updatedAtMs >= anchor.updatedAtMs) continue;
                    UnifiedDisplayOriginMm const before = sib;
                    DisplayConstantsDetail::AlignSiblingToAnchor(
                        sib, anchor.xMm, anchor.yMm, anchor.widthMm, anchor.heightMm,
                        anchor.rotationDegrees, anchor.updatedAtMs);
                    if (!(before == sib)) changed = true;
                }
            }
        }
        if (localOrigins.size() > kMaxRememberedDisplayOrigins)
        {
            std::unordered_set<std::string> protectedKeys;
            if (physicalTopology != nullptr)
            {
                for (auto const& g : physicalTopology->mergedGroups)
                {
                    for (auto const& ep : g.endpointKeys)
                    {
                        std::string const origKey = DisplayConstantsDetail::EndpointToOriginKey(ep);
                        if (!origKey.empty())
                        {
                            protectedKeys.insert(origKey);
                        }
                    }
                }
            }
            DisplayConstantsDetail::CapRememberedOrigins(localOrigins, protectedKeys);
            changed = (localOrigins != snapshotBefore);
        }
        return changed;
    }

    // 【权威写入路径】用户 / 权威来源确认过的布局 → 落盘为“物理常量”。
    // - 每个有限坐标的活跃屏 upsert 自己的 hostId#displayKey 槽位（含归一化旋转）。
    // - 同一合并组内未活跃的兄弟端点永不抹除：按物理中心对齐跟随移动，并保留兄弟自己的尺寸 / 旋转。
    // - 合并 layout.canonicalOrigins（LWW），最终 LRU 封顶，保护活跃键及其合并组兄弟键。
    inline void RecordAuthoritativeDisplayConstants(
        std::unordered_map<std::string, UnifiedDisplayOriginMm>& origins,
        UnifiedWorkspaceLayout const& layout,
        PhysicalTopologyConfig const* fallbackTopology = nullptr,
        int64_t authoritativeStampMs = 0,
        std::unordered_map<std::string, DisplayModeCustody> const* modeHints = nullptr)
    {
        PhysicalTopologyConfig const* effectiveTopology =
            DisplayConstantsDetail::PickTopology(layout, fallbackTopology);

        for (auto it = origins.begin(); it != origins.end(); )
        {
            if (IsInvalidRememberedDisplayOriginKey(it->first))
            {
                it = origins.erase(it);
            }
            else
            {
                ++it;
            }
        }

        int64_t const incomingStamp = layout.updatedAtMs > 0 ? layout.updatedAtMs : 0;
        int64_t const baseStamp = authoritativeStampMs > 0 ? authoritativeStampMs : incomingStamp;
        std::unordered_set<std::string> activeKeys;
        activeKeys.reserve(layout.displays.size());
        struct Recorded
        {
            UnifiedDisplayPlacement const* disp;
            int64_t stamp;
        };
        std::vector<Recorded> recorded;
        recorded.reserve(layout.displays.size());

        for (auto const& d : layout.displays)
        {
            if (d.hostId.empty() || IsInvalidDisplayKey(d.displayKey)) continue;
            if (!std::isfinite(d.xMm) || !std::isfinite(d.yMm)) continue;
            std::string const key = MakeRememberedDisplayOriginKey(d.hostId, d.displayKey);
            activeKeys.insert(key);
            int64_t effectiveStamp = baseStamp;
            double w = (std::isfinite(d.widthMm) && d.widthMm > 0.0) ? d.widthMm : 0.0;
            double h = (std::isfinite(d.heightMm) && d.heightMm > 0.0) ? d.heightMm : 0.0;
            if (auto it = origins.find(key); it != origins.end())
            {
                bool ownMoved = true;
                if (std::isfinite(it->second.xMm) && std::isfinite(it->second.yMm))
                {
                    ownMoved = (std::fabs(d.xMm - it->second.xMm) > 1.0)
                        || (std::fabs(d.yMm - it->second.yMm) > 1.0);
                }
                if (effectiveStamp <= 0 && !ownMoved)
                {
                    effectiveStamp = it->second.updatedAtMs > 0 ? it->second.updatedAtMs : 0;
                }
                if (!DisplayConstantsDetail::HasValidSize(w, h)
                    && DisplayConstantsDetail::HasValidSize(it->second.widthMm, it->second.heightMm))
                {
                    w = it->second.widthMm;
                    h = it->second.heightMm;
                }
            }
            UnifiedDisplayOriginMm own{
                d.xMm, d.yMm, effectiveStamp, w, h, NormalizeRotationDegrees(d.rotationDegrees) };
            int const ownRot = own.rotationDegrees;
            if (auto prevIt = origins.find(key); prevIt != origins.end())
            {
                // 保留自己上一次托管的第 2 层字段（再由 modeHints 覆盖）。
                DisplayConstantsDetail::CarryMissingLayer2(own, prevIt->second, ownRot);
            }
            if (auto const* hint = DisplayConstantsDetail::FindModeHint(modeHints, key))
            {
                DisplayConstantsDetail::ApplyModeHint(own, *hint, ownRot);
            }
            if (modeHints != nullptr
                && !DisplayConstantsDetail::HasDimPair(own.logicalWidth, own.logicalHeight)
                && std::isfinite(d.logicalW) && std::isfinite(d.logicalH) && d.logicalW >= 1.0 && d.logicalH >= 1.0)
            {
                own.logicalWidth = static_cast<int>(std::llround(d.logicalW));
                own.logicalHeight = static_cast<int>(std::llround(d.logicalH));
            }
            DisplayConstantsDetail::TransposeLayer2ToRotation(own, ownRot);
            origins[key] = own;
            recorded.push_back(Recorded{ &d, effectiveStamp });
        }

        std::unordered_set<std::string> protectedKeys = activeKeys;
        if (effectiveTopology != nullptr && !effectiveTopology->mergedGroups.empty())
        {
            for (auto const& rec : recorded)
            {
                auto const& d = *rec.disp;
                auto const* group = DisplayConstantsDetail::FindGroupContainingEndpoint(
                    effectiveTopology, d.hostId, d.displayKey);
                if (group == nullptr) continue;
                std::string const selfKey = MakeRememberedDisplayOriginKey(d.hostId, d.displayKey);
                bool const dispHasSize = DisplayConstantsDetail::HasValidSize(d.widthMm, d.heightMm);
                for (auto const& candidateEp : group->endpointKeys)
                {
                    std::string const sibKey = DisplayConstantsDetail::EndpointToOriginKey(candidateEp);
                    if (sibKey.empty() || sibKey == selfKey) continue;
                    protectedKeys.insert(sibKey);
                    if (activeKeys.find(sibKey) != activeKeys.end()) continue;

                    // 兄弟端点（未活跃）：强制同步旋转、按旋转奇偶对齐物理尺寸、按权威中心对齐；
                    // 兄弟自己的第 2 层字段（逻辑 / 像素分辨率、HiDPI、刷新率）绝不被活跃屏覆盖，仅转置奇偶性。
                    UnifiedDisplayOriginMm sib{};
                    if (auto sibIt = origins.find(sibKey); sibIt != origins.end()) sib = sibIt->second;
                    if (!std::isfinite(sib.xMm) || !std::isfinite(sib.yMm))
                    {
                        sib.xMm = d.xMm;
                        sib.yMm = d.yMm;
                    }
                    auto const [anchorW, anchorH] = dispHasSize
                        ? AlignPhysicalSizeToRotation(d.widthMm, d.heightMm, NormalizeRotationDegrees(d.rotationDegrees))
                        : std::pair<double, double>{ 0.0, 0.0 };
                    DisplayConstantsDetail::AlignSiblingToAnchor(
                        sib, d.xMm, d.yMm, anchorW, anchorH, NormalizeRotationDegrees(d.rotationDegrees), rec.stamp);
                    origins[sibKey] = sib;
                }
            }
        }

        if (layout.canonicalOrigins.has_value() && !layout.canonicalOrigins->empty())
        {
            MergeCanonicalDisplayOrigins(origins, *layout.canonicalOrigins, effectiveTopology);
        }

        DisplayConstantsDetail::CapRememberedOrigins(origins, protectedKeys);
    }

    // 【运行期只读路径】OS / 对端上报的运行时布局只允许为“从未记录过”的新 key 播种初始常量：
    // 已存在 key 的坐标 / 尺寸 / 旋转 / 时间戳一律不覆盖。新 key 若有合并组兄弟已记录，
    // 则按兄弟物理中心对齐播种；否则用该屏的初始摆放。layout.canonicalOrigins 经 LWW 合并。
    inline void RecordInitialDisplayConstantsIfMissing(
        std::unordered_map<std::string, UnifiedDisplayOriginMm>& origins,
        UnifiedWorkspaceLayout const& layout,
        PhysicalTopologyConfig const* fallbackTopology = nullptr,
        std::unordered_map<std::string, DisplayModeCustody> const* modeHints = nullptr)
    {
        PhysicalTopologyConfig const* effectiveTopology =
            DisplayConstantsDetail::PickTopology(layout, fallbackTopology);

        for (auto it = origins.begin(); it != origins.end(); )
        {
            if (IsInvalidRememberedDisplayOriginKey(it->first))
            {
                it = origins.erase(it);
            }
            else
            {
                ++it;
            }
        }

        int64_t const incomingStamp = layout.updatedAtMs > 0 ? layout.updatedAtMs : 0;
        std::unordered_set<std::string> protectedKeys;

        for (auto const& d : layout.displays)
        {
            if (d.hostId.empty() || IsInvalidDisplayKey(d.displayKey)) continue;
            if (!std::isfinite(d.xMm) || !std::isfinite(d.yMm)) continue;
            std::string const key = MakeRememberedDisplayOriginKey(d.hostId, d.displayKey);
            protectedKeys.insert(key);

            auto const* group = DisplayConstantsDetail::FindGroupContainingEndpoint(
                effectiveTopology, d.hostId, d.displayKey);
            if (group != nullptr)
            {
                for (auto const& ep : group->endpointKeys)
                {
                    std::string const sibKey = DisplayConstantsDetail::EndpointToOriginKey(ep);
                    if (!sibKey.empty() && sibKey != key) protectedKeys.insert(sibKey);
                }
            }
            if (auto existing = origins.find(key); existing != origins.end())
            {
                // 只读路径不覆盖已有记录；仅为旧版记录回填缺失的第 2 层字段（不动时间戳 / 坐标 / 尺寸 / 旋转）。
                if (auto const* hint = DisplayConstantsDetail::FindModeHint(modeHints, key))
                {
                    UnifiedDisplayOriginMm filler{};
                    DisplayConstantsDetail::ApplyModeHint(
                        filler, *hint, existing->second.rotationDegrees >= 0
                            ? existing->second.rotationDegrees : NormalizeRotationDegrees(d.rotationDegrees));
                    DisplayConstantsDetail::CarryMissingLayer2(
                        existing->second, filler, existing->second.rotationDegrees);
                }
                continue;
            }

            double const w = (std::isfinite(d.widthMm) && d.widthMm > 0.0) ? d.widthMm : 0.0;
            double const h = (std::isfinite(d.heightMm) && d.heightMm > 0.0) ? d.heightMm : 0.0;
            UnifiedDisplayOriginMm seed{
                d.xMm, d.yMm, incomingStamp, w, h, NormalizeRotationDegrees(d.rotationDegrees) };
            // 播种该端点自己的第 2 层：优先采用调用方提供的原生 / 最优像素分辨率 + 最高刷新率。
            if (auto const* hint = DisplayConstantsDetail::FindModeHint(modeHints, key))
            {
                DisplayConstantsDetail::ApplyModeHint(seed, *hint, seed.rotationDegrees);
            }
            if (modeHints != nullptr
                && !DisplayConstantsDetail::HasDimPair(seed.logicalWidth, seed.logicalHeight)
                && std::isfinite(d.logicalW) && std::isfinite(d.logicalH) && d.logicalW >= 1.0 && d.logicalH >= 1.0)
            {
                seed.logicalWidth = static_cast<int>(std::llround(d.logicalW));
                seed.logicalHeight = static_cast<int>(std::llround(d.logicalH));
                DisplayConstantsDetail::TransposeLayer2ToRotation(seed, seed.rotationDegrees);
            }

            if (group != nullptr)
            {
                UnifiedDisplayOriginMm const* bestSib = nullptr;
                for (auto const& ep : group->endpointKeys)
                {
                    std::string const sibKey = DisplayConstantsDetail::EndpointToOriginKey(ep);
                    if (sibKey.empty() || sibKey == key) continue;
                    auto sibIt = origins.find(sibKey);
                    if (sibIt == origins.end()) continue;
                    if (!std::isfinite(sibIt->second.xMm) || !std::isfinite(sibIt->second.yMm)) continue;
                    if (bestSib == nullptr || sibIt->second.updatedAtMs > bestSib->updatedAtMs)
                    {
                        bestSib = &sibIt->second;
                    }
                }
                if (bestSib != nullptr)
                {
                    seed.updatedAtMs = bestSib->updatedAtMs;
                    if (DisplayConstantsDetail::HasValidSize(bestSib->widthMm, bestSib->heightMm)
                        && DisplayConstantsDetail::HasValidSize(w, h))
                    {
                        seed.xMm = DisplayConstantsDetail::Round1(bestSib->xMm + (bestSib->widthMm - w) * 0.5);
                        seed.yMm = DisplayConstantsDetail::Round1(bestSib->yMm + (bestSib->heightMm - h) * 0.5);
                    }
                    else
                    {
                        seed.xMm = bestSib->xMm;
                        seed.yMm = bestSib->yMm;
                    }
                }
            }
            origins[key] = seed;
        }

        if (layout.canonicalOrigins.has_value() && !layout.canonicalOrigins->empty())
        {
            MergeCanonicalDisplayOrigins(origins, *layout.canonicalOrigins, effectiveTopology);
        }
        DisplayConstantsDetail::CapRememberedOrigins(origins, protectedKeys);
    }

    // 兼容包装：历史调用点（AppState / Config）沿用“记录”语义，现改为共享槽位永不抹除兄弟的权威写入。
    inline void RecordRememberedDisplayOrigins(
        std::unordered_map<std::string, UnifiedDisplayOriginMm>& origins,
        UnifiedWorkspaceLayout const& layout,
        PhysicalTopologyConfig const* fallbackTopology = nullptr)
    {
        RecordAuthoritativeDisplayConstants(origins, layout, fallbackTopology, 0);
    }

    struct PeerLinkConfig
    {
        std::string localHostId;
        std::string localIdPubHex;   // 可选兼容旧版字段
        std::string localIdPrivHex;  // 可选兼容旧版字段
        std::optional<TrustedPeerRecord> trustedPeer;
        UnifiedWorkspaceLayout unifiedLayout{};
        SharedPeerLayout sharedLayout{}; // 可选兼容旧版字段
        // 暂离屏幕坐标记忆：key = hostId + "#" + displayKey，最多持久化 32 条
        std::unordered_map<std::string, UnifiedDisplayOriginMm> rememberedDisplayOrigins;
        // 物理连接拓扑持久化配置（合并屏组、单屏端口覆盖、显式拆分对）
        std::optional<PhysicalTopologyConfig> physicalTopology;

        bool HasLocalIdentity() const noexcept
        {
            return !localHostId.empty();
        }

        bool IsPaired() const noexcept
        {
            return trustedPeer.has_value() && trustedPeer->IsValid();
        }

        bool operator==(PeerLinkConfig const&) const = default;
    };

    inline std::string SerializePeerLinkConfig(PeerLinkConfig const& cfg)
    {
        Json::Object obj;
        obj["v"] = kProtocolVersion;
        obj["localHostId"] = cfg.localHostId;
        if (!cfg.localIdPubHex.empty()) obj["localIdPubHex"] = cfg.localIdPubHex;
        if (!cfg.localIdPrivHex.empty()) obj["localIdPrivHex"] = cfg.localIdPrivHex;
        if (cfg.trustedPeer && cfg.trustedPeer->IsValid())
        {
            Json::Object peer;
            peer["peerHostId"] = cfg.trustedPeer->peerHostId;
            peer["peerHostName"] = cfg.trustedPeer->peerHostName;
            peer["peerOs"] = NormalizeOsTag(cfg.trustedPeer->peerOs);
            peer["pairedAtMs"] = cfg.trustedPeer->pairedAtMs;
            peer["peerIdPubHex"] = cfg.trustedPeer->peerIdPubHex;
            obj["trustedPeer"] = std::move(peer);
        }
        obj["unifiedLayout"] = ToJson(cfg.unifiedLayout);
        obj["sharedLayout"] = ToJson(cfg.sharedLayout);
        if (!cfg.rememberedDisplayOrigins.empty())
        {
            Json::Object origins;
            size_t count = 0;
            for (auto const& [k, v] : cfg.rememberedDisplayOrigins)
            {
                if (IsInvalidRememberedDisplayOriginKey(k) || !std::isfinite(v.xMm) || !std::isfinite(v.yMm)) continue;
                if (count >= kMaxRememberedDisplayOrigins) break;
                origins[k] = ToJson(v);
                ++count;
            }
            if (!origins.empty())
            {
                obj["rememberedDisplayOrigins"] = std::move(origins);
            }
        }
        if (cfg.physicalTopology.has_value() && !cfg.physicalTopology->IsEmpty())
        {
            obj["physicalTopology"] = ToJson(*cfg.physicalTopology);
        }
        return Json::Stringify(Json::Value(std::move(obj)));
    }

    inline std::optional<PeerLinkConfig> ParsePeerLinkConfig(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return std::nullopt;
        PeerLinkConfig cfg{};
        if (auto const* p = root->Get("localHostId")) cfg.localHostId = p->AsString();
        if (auto const* p = root->Get("localIdPubHex")) cfg.localIdPubHex = p->AsString();
        if (auto const* p = root->Get("localIdPrivHex")) cfg.localIdPrivHex = p->AsString();
        if (auto const* tp = root->Get("trustedPeer"); tp && tp->IsObject())
        {
            TrustedPeerRecord rec{};
            if (auto const* p = tp->Get("peerHostId")) rec.peerHostId = p->AsString();
            if (auto const* p = tp->Get("peerHostName")) rec.peerHostName = p->AsString();
            if (auto const* p = tp->Get("peerOs")) rec.peerOs = NormalizeOsTag(p->AsString());
            if (auto const* p = tp->Get("pairedAtMs")) rec.pairedAtMs = p->AsInt64();
            if (auto const* p = tp->Get("peerIdPubHex")) rec.peerIdPubHex = p->AsString();
            if (rec.IsValid())
            {
                cfg.trustedPeer = std::move(rec);
            }
        }
        if (auto const* ul = root->Get("unifiedLayout"))
        {
            if (auto parsed = ParseUnifiedWorkspaceLayoutValue(*ul))
            {
                cfg.unifiedLayout = std::move(*parsed);
            }
        }
        if (auto const* sl = root->Get("sharedLayout"))
        {
            if (auto parsed = ParseSharedPeerLayoutValue(*sl))
            {
                cfg.sharedLayout = std::move(*parsed);
            }
        }
        if (auto const* ro = root->Get("rememberedDisplayOrigins"); ro && ro->IsObject())
        {
            if (auto const* mapObj = ro->AsObject())
            {
                size_t count = 0;
                for (auto const& [k, val] : *mapObj)
                {
                    if (count >= kMaxRememberedDisplayOrigins) break;
                    if (IsInvalidRememberedDisplayOriginKey(k) || !val.IsObject()) continue;
                    auto parsedEntry = ParseUnifiedDisplayOriginMm(val);
                    if (!parsedEntry) continue;
                    UnifiedDisplayOriginMm const entry = *parsedEntry;
                    cfg.rememberedDisplayOrigins[k] = entry;
                    ++count;
                }
            }
        }
        if (auto const* pt = root->Get("physicalTopology"); pt && pt->IsObject())
        {
            if (auto parsedPt = ParsePhysicalTopologyConfigValue(*pt); parsedPt && !parsedPt->IsEmpty())
            {
                cfg.physicalTopology = std::move(*parsedPt);
            }
        }
        return cfg;
    }

    inline bool HasInvalidDisplayKeysInPeerLinkConfigJson(std::string_view json)
    {
        auto root = Json::Parse(json);
        if (!root || !root->IsObject()) return false;
        if (auto const* ro = root->Get("rememberedDisplayOrigins"); ro && ro->IsObject())
        {
            if (auto const* mapObj = ro->AsObject())
            {
                for (auto const& [k, val] : *mapObj)
                {
                    (void)val;
                    if (IsInvalidRememberedDisplayOriginKey(k)) return true;
                }
            }
        }
        if (auto const* ul = root->Get("unifiedLayout"); ul && ul->IsObject())
        {
            if (auto const* displaysVal = ul->Get("displays"); displaysVal && displaysVal->AsArray())
            {
                for (auto const& item : *displaysVal->AsArray())
                {
                    if (!item.IsObject()) continue;
                    auto const* dk = item.Get("displayKey");
                    if (!dk || IsInvalidDisplayKey(dk->AsString())) return true;
                }
            }
            if (auto const* co = ul->Get("canonicalOrigins"); co && co->IsObject())
            {
                if (auto const* mapObj = co->AsObject())
                {
                    for (auto const& [k, val] : *mapObj)
                    {
                        (void)val;
                        if (IsInvalidRememberedDisplayOriginKey(k)) return true;
                    }
                }
            }
        }
        return false;
    }
} // namespace PeerProtocol
