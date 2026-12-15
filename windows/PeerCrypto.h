#pragma once

// MiDisplay Peer Link 加密原语与会话加解密状态机：
// - Windows (_WIN32): 100% 基于原生 bcrypt.lib (CNG) —— P-256 ECDH (含 BCRYPT_KDF_RAW_SECRET 32B 端序翻转)、
//   ECDSA-P256-SHA256 (64B raw r||s)、AES-256-GCM (12B header AAD + 12B nonce + 16B tag) 与 CSPRNG。
// - macOS (__APPLE__, 单元测试宿主): 相同 API 经由 Security.framework + 便携 AES-256-GCM 实现，
//   便于在 macOS 上直接验证全部 NIST P-256 + HKDF + AES-256-GCM 黄金测试向量。

#include "PeerProtocol.h"

#include <array>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace PeerCrypto
{
    struct P256KeyPair
    {
        std::array<uint8_t, PeerProtocol::kX963PublicKeyBytes> publicKeyX963{}; // 0x04 || X || Y (65B)
        std::array<uint8_t, 32> privateKeyRaw{};                                 // 大端标量 d (32B)

        std::string PublicKeyHex() const { return PeerProtocol::BytesToHex(publicKeyX963); }
        std::string PrivateKeyHex() const { return PeerProtocol::BytesToHex(privateKeyRaw); }
        std::string Fingerprint() const { return PeerProtocol::ComputeIdentityFingerprint(publicKeyX963); }
    };

    // 生成密码学安全随机字节 / 16B 握手 Nonce / 6 位配对码 / UUID v4 hostId
    bool GenerateRandomBytes(uint8_t* out, size_t len) noexcept;
    std::array<uint8_t, 16> GenerateNonce16();
    std::string GenerateSixDigitPairingCode();
    std::string GenerateUuidV4();

    // P-256 密钥生成（可用于持久身份密钥或一次性 ECDH 密钥）
    std::optional<P256KeyPair> GenerateP256KeyPair();

    // P-256 ECDH：返回标准 32 字节大端 X 坐标 shared_x_be32（Windows 内部自动翻转 BCrypt 小端输出）
    std::optional<std::array<uint8_t, 32>> ComputeEcdhSharedSecretBe32(
        P256KeyPair const& localKeyPair,
        std::array<uint8_t, PeerProtocol::kX963PublicKeyBytes> const& peerPublicX963);

    // ECDSA-P256-SHA256 签名与验签（64 字节原始 r_be[32] || s_be[32]）
    std::optional<std::array<uint8_t, PeerProtocol::kRawSignatureBytes>> EcdsaSignRaw64(
        P256KeyPair const& localIdentity,
        uint8_t const* message,
        size_t messageLen);

    bool EcdsaVerifyRaw64(
        std::array<uint8_t, PeerProtocol::kX963PublicKeyBytes> const& peerIdentityX963,
        uint8_t const* message,
        size_t messageLen,
        std::array<uint8_t, PeerProtocol::kRawSignatureBytes> const& rawSig64);

    // AES-256-GCM 加解密（12B Nonce, 任意 AAD, 16B Tag）
    struct GcmSealedOutput
    {
        std::vector<uint8_t> ciphertext;
        std::array<uint8_t, PeerProtocol::kGcmTagBytes> tag{};
    };

    std::optional<GcmSealedOutput> Aes256GcmSeal(
        std::array<uint8_t, 32> const& key,
        std::array<uint8_t, PeerProtocol::kGcmNonceBytes> const& nonce,
        uint8_t const* aad,
        size_t aadLen,
        uint8_t const* plaintext,
        size_t plaintextLen);

    std::optional<std::vector<uint8_t>> Aes256GcmOpen(
        std::array<uint8_t, 32> const& key,
        std::array<uint8_t, PeerProtocol::kGcmNonceBytes> const& nonce,
        uint8_t const* aad,
        size_t aadLen,
        uint8_t const* ciphertext,
        size_t ciphertextLen,
        std::array<uint8_t, PeerProtocol::kGcmTagBytes> const& tag);

    // =========================================================================
    // 握手后全双工加密二进制帧通道（严格单调 64 位防重放计数器，从 1 开始）
    // =========================================================================
    class SessionCipher
    {
    public:
        SessionCipher(PeerProtocol::SessionKeys const& keys, bool isClientRole) noexcept
            : m_sendKey(isClientRole ? keys.clientToServerKey : keys.serverToClientKey)
            , m_recvKey(isClientRole ? keys.serverToClientKey : keys.clientToServerKey)
            , m_sendDir(isClientRole ? PeerProtocol::FrameDirection::ClientToServer : PeerProtocol::FrameDirection::ServerToClient)
            , m_recvDir(isClientRole ? PeerProtocol::FrameDirection::ServerToClient : PeerProtocol::FrameDirection::ClientToServer)
        {
        }

        // 封装完整在线加密帧：[12B Header (AAD)][payloadLen B Ciphertext][16B GCM Tag]
        std::optional<std::vector<uint8_t>> SealFrame(
            PeerProtocol::PeerMessageType msgType,
            uint8_t const* payload,
            size_t payloadLen,
            uint16_t streamId = 0,
            uint8_t flags = 0)
        {
            if (payloadLen > PeerProtocol::kMaxFramePayloadBytes)
            {
                return std::nullopt;
            }
            std::lock_guard<std::mutex> lock(m_sendMutex);
            uint64_t counter = m_nextSendCounter;
            if (counter == 0)
            {
                return std::nullopt; // 64-bit 溢出保护
            }

            PeerProtocol::FrameHeader hdr{};
            hdr.payloadLen = static_cast<uint32_t>(payloadLen);
            hdr.msgType = msgType;
            hdr.flags = flags;
            hdr.streamId = streamId;
            hdr.seqLow32 = static_cast<uint32_t>(counter & 0xFFFFFFFFu);

            auto headerBytes = PeerProtocol::EncodeFrameHeader(hdr);
            auto nonce = PeerProtocol::BuildGcmNonce(m_sendDir, counter);
            auto sealed = Aes256GcmSeal(
                m_sendKey,
                nonce,
                headerBytes.data(),
                headerBytes.size(),
                payload,
                payloadLen);
            if (!sealed)
            {
                return std::nullopt;
            }

            m_nextSendCounter += 1;

            std::vector<uint8_t> wire;
            wire.reserve(PeerProtocol::kFrameHeaderBytes + sealed->ciphertext.size() + PeerProtocol::kGcmTagBytes);
            wire.insert(wire.end(), headerBytes.begin(), headerBytes.end());
            wire.insert(wire.end(), sealed->ciphertext.begin(), sealed->ciphertext.end());
            wire.insert(wire.end(), sealed->tag.begin(), sealed->tag.end());
            return wire;
        }

        struct DecryptedFrame
        {
            PeerProtocol::FrameHeader header{};
            std::vector<uint8_t> payload;
        };

        // 拆封并验签在线加密帧；若 seqLow32 != expectedCounter 或 GCM Tag 校验失败则拒绝（防重放/防篡改）
        std::optional<DecryptedFrame> OpenFrame(
            std::array<uint8_t, PeerProtocol::kFrameHeaderBytes> const& headerBytes,
            uint8_t const* ciphertext,
            size_t ciphertextLen,
            std::array<uint8_t, PeerProtocol::kGcmTagBytes> const& tag)
        {
            auto hdrOpt = PeerProtocol::DecodeFrameHeader(headerBytes);
            if (!hdrOpt || hdrOpt->payloadLen != ciphertextLen)
            {
                return std::nullopt;
            }

            std::lock_guard<std::mutex> lock(m_recvMutex);
            uint64_t expectedCounter = m_expectedRecvCounter;
            if (hdrOpt->seqLow32 != static_cast<uint32_t>(expectedCounter & 0xFFFFFFFFu))
            {
                return std::nullopt;
            }

            auto nonce = PeerProtocol::BuildGcmNonce(m_recvDir, expectedCounter);
            auto plain = Aes256GcmOpen(
                m_recvKey,
                nonce,
                headerBytes.data(),
                headerBytes.size(),
                ciphertext,
                ciphertextLen,
                tag);
            if (!plain)
            {
                return std::nullopt;
            }

            m_expectedRecvCounter += 1;
            return DecryptedFrame{ *hdrOpt, std::move(*plain) };
        }

        std::optional<DecryptedFrame> OpenWireFrame(uint8_t const* wire, size_t wireLen)
        {
            if (!wire || wireLen < PeerProtocol::kFrameHeaderBytes + PeerProtocol::kGcmTagBytes)
            {
                return std::nullopt;
            }
            std::array<uint8_t, PeerProtocol::kFrameHeaderBytes> hdrBytes{};
            std::memcpy(hdrBytes.data(), wire, PeerProtocol::kFrameHeaderBytes);
            size_t cipherLen = wireLen - PeerProtocol::kFrameHeaderBytes - PeerProtocol::kGcmTagBytes;
            std::array<uint8_t, PeerProtocol::kGcmTagBytes> tag{};
            std::memcpy(tag.data(), wire + PeerProtocol::kFrameHeaderBytes + cipherLen, PeerProtocol::kGcmTagBytes);
            return OpenFrame(hdrBytes, wire + PeerProtocol::kFrameHeaderBytes, cipherLen, tag);
        }

        uint64_t NextSendCounter() const noexcept { return m_nextSendCounter; }
        uint64_t ExpectedRecvCounter() const noexcept { return m_expectedRecvCounter; }

    private:
        std::array<uint8_t, 32> m_sendKey{};
        std::array<uint8_t, 32> m_recvKey{};
        PeerProtocol::FrameDirection m_sendDir;
        PeerProtocol::FrameDirection m_recvDir;
        std::mutex m_sendMutex;
        std::mutex m_recvMutex;
        uint64_t m_nextSendCounter{ 1 };
        uint64_t m_expectedRecvCounter{ 1 };
    };
} // namespace PeerCrypto
