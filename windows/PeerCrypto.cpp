#include "PeerCrypto.h"

#include <cstdio>
#include <cstring>

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <bcrypt.h>

#pragma comment(lib, "bcrypt.lib")

namespace PeerCrypto
{
    namespace
    {
        struct AlgHandle
        {
            BCRYPT_ALG_HANDLE h{ nullptr };
            ~AlgHandle() noexcept
            {
                if (h) ::BCryptCloseAlgorithmProvider(h, 0);
            }
        };

        struct KeyHandle
        {
            BCRYPT_KEY_HANDLE h{ nullptr };
            ~KeyHandle() noexcept
            {
                if (h) ::BCryptDestroyKey(h);
            }
        };

        struct SecretHandle
        {
            BCRYPT_SECRET_HANDLE h{ nullptr };
            ~SecretHandle() noexcept
            {
                if (h) ::BCryptDestroySecret(h);
            }
        };
    } // namespace

    bool GenerateRandomBytes(uint8_t* out, size_t len) noexcept
    {
        if (!out || len == 0) return len == 0;
        return ::BCryptGenRandom(
            nullptr,
            out,
            static_cast<ULONG>(len),
            BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
    }

    std::optional<P256KeyPair> GenerateP256KeyPair()
    {
        AlgHandle alg;
        if (::BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) != 0)
        {
            return std::nullopt;
        }
        KeyHandle key;
        if (::BCryptGenerateKeyPair(alg.h, &key.h, 256, 0) != 0)
        {
            return std::nullopt;
        }
        if (::BCryptFinalizeKeyPair(key.h, 0) != 0)
        {
            return std::nullopt;
        }

        ULONG cbPriv = 0;
        if (::BCryptExportKey(key.h, nullptr, BCRYPT_ECCPRIVATE_BLOB, nullptr, 0, &cbPriv, 0) != 0
            || cbPriv < PeerProtocol::kEccPrivateBlobBytes)
        {
            return std::nullopt;
        }
        std::vector<uint8_t> privBlob(cbPriv);
        if (::BCryptExportKey(key.h, nullptr, BCRYPT_ECCPRIVATE_BLOB, privBlob.data(), cbPriv, &cbPriv, 0) != 0)
        {
            return std::nullopt;
        }

        auto pubX963 = PeerProtocol::EccPublicBlobToX963(privBlob.data(), privBlob.size());
        if (!pubX963)
        {
            return std::nullopt;
        }

        P256KeyPair pair{};
        pair.publicKeyX963 = *pubX963;
        std::memcpy(
            pair.privateKeyRaw.data(),
            privBlob.data() + PeerProtocol::kEccBlobHeaderBytes + 64,
            32);
        return pair;
    }

    std::optional<std::array<uint8_t, 32>> ComputeEcdhSharedSecretBe32(
        P256KeyPair const& localKeyPair,
        std::array<uint8_t, PeerProtocol::kX963PublicKeyBytes> const& peerPublicX963)
    {
        auto privBlob = PeerProtocol::RawP256ToEccPrivateBlob(
            localKeyPair.publicKeyX963,
            localKeyPair.privateKeyRaw,
            BCRYPT_ECDH_PRIVATE_P256_MAGIC);
        auto pubBlob = PeerProtocol::X963ToEccPublicBlob(
            peerPublicX963,
            BCRYPT_ECDH_PUBLIC_P256_MAGIC);
        if (!privBlob || !pubBlob)
        {
            return std::nullopt;
        }

        AlgHandle alg;
        if (::BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_ECDH_P256_ALGORITHM, nullptr, 0) != 0)
        {
            return std::nullopt;
        }

        KeyHandle privKey;
        if (::BCryptImportKeyPair(
                alg.h,
                nullptr,
                BCRYPT_ECCPRIVATE_BLOB,
                &privKey.h,
                privBlob->data(),
                static_cast<ULONG>(privBlob->size()),
                0) != 0)
        {
            return std::nullopt;
        }

        KeyHandle peerPubKey;
        if (::BCryptImportKeyPair(
                alg.h,
                nullptr,
                BCRYPT_ECCPUBLIC_BLOB,
                &peerPubKey.h,
                pubBlob->data(),
                static_cast<ULONG>(pubBlob->size()),
                0) != 0)
        {
            return std::nullopt;
        }

        SecretHandle secret;
        if (::BCryptSecretAgreement(privKey.h, peerPubKey.h, &secret.h, 0) != 0)
        {
            return std::nullopt;
        }

        std::array<uint8_t, 32> rawLittleEndian{};
        ULONG cbDerived = 0;
        if (::BCryptDeriveKey(
                secret.h,
                BCRYPT_KDF_RAW_SECRET,
                nullptr,
                rawLittleEndian.data(),
                static_cast<ULONG>(rawLittleEndian.size()),
                &cbDerived,
                0) != 0 || cbDerived != 32u)
        {
            return std::nullopt;
        }

        // CRITICAL: Windows BCRYPT_KDF_RAW_SECRET 输出小端 X 坐标，必须翻转为大端 32 字节！
        return PeerProtocol::Reverse32Bytes(rawLittleEndian);
    }

    std::optional<std::array<uint8_t, PeerProtocol::kRawSignatureBytes>> EcdsaSignRaw64(
        P256KeyPair const& localIdentity,
        uint8_t const* message,
        size_t messageLen)
    {
        auto privBlob = PeerProtocol::RawP256ToEccPrivateBlob(
            localIdentity.publicKeyX963,
            localIdentity.privateKeyRaw,
            BCRYPT_ECDSA_PRIVATE_P256_MAGIC);
        if (!privBlob)
        {
            return std::nullopt;
        }

        AlgHandle alg;
        if (::BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) != 0)
        {
            return std::nullopt;
        }

        KeyHandle privKey;
        if (::BCryptImportKeyPair(
                alg.h,
                nullptr,
                BCRYPT_ECCPRIVATE_BLOB,
                &privKey.h,
                privBlob->data(),
                static_cast<ULONG>(privBlob->size()),
                0) != 0)
        {
            return std::nullopt;
        }

        auto hash = PeerProtocol::Sha256(message, messageLen);
        std::array<uint8_t, PeerProtocol::kRawSignatureBytes> sig{};
        ULONG cbSig = 0;
        if (::BCryptSignHash(
                privKey.h,
                nullptr,
                hash.data(),
                static_cast<ULONG>(hash.size()),
                sig.data(),
                static_cast<ULONG>(sig.size()),
                &cbSig,
                0) != 0 || cbSig != PeerProtocol::kRawSignatureBytes)
        {
            return std::nullopt;
        }
        return sig;
    }

    bool EcdsaVerifyRaw64(
        std::array<uint8_t, PeerProtocol::kX963PublicKeyBytes> const& peerIdentityX963,
        uint8_t const* message,
        size_t messageLen,
        std::array<uint8_t, PeerProtocol::kRawSignatureBytes> const& rawSig64)
    {
        auto pubBlob = PeerProtocol::X963ToEccPublicBlob(
            peerIdentityX963,
            BCRYPT_ECDSA_PUBLIC_P256_MAGIC);
        if (!pubBlob)
        {
            return false;
        }

        AlgHandle alg;
        if (::BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) != 0)
        {
            return false;
        }

        KeyHandle pubKey;
        if (::BCryptImportKeyPair(
                alg.h,
                nullptr,
                BCRYPT_ECCPUBLIC_BLOB,
                &pubKey.h,
                pubBlob->data(),
                static_cast<ULONG>(pubBlob->size()),
                0) != 0)
        {
            return false;
        }

        auto hash = PeerProtocol::Sha256(message, messageLen);
        return ::BCryptVerifySignature(
            pubKey.h,
            nullptr,
            hash.data(),
            static_cast<ULONG>(hash.size()),
            const_cast<PUCHAR>(rawSig64.data()),
            static_cast<ULONG>(rawSig64.size()),
            0) == 0;
    }

    std::optional<GcmSealedOutput> Aes256GcmSeal(
        std::array<uint8_t, 32> const& key,
        std::array<uint8_t, PeerProtocol::kGcmNonceBytes> const& nonce,
        uint8_t const* aad,
        size_t aadLen,
        uint8_t const* plaintext,
        size_t plaintextLen)
    {
        AlgHandle alg;
        if (::BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0)
        {
            return std::nullopt;
        }
        if (::BCryptSetProperty(
                alg.h,
                BCRYPT_CHAINING_MODE,
                reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                sizeof(BCRYPT_CHAIN_MODE_GCM),
                0) != 0)
        {
            return std::nullopt;
        }

        KeyHandle symKey;
        if (::BCryptGenerateSymmetricKey(
                alg.h,
                &symKey.h,
                nullptr,
                0,
                const_cast<PUCHAR>(key.data()),
                static_cast<ULONG>(key.size()),
                0) != 0)
        {
            return std::nullopt;
        }

        GcmSealedOutput out{};
        out.ciphertext.resize(plaintextLen);
        uint8_t dummy = 0;

        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authInfo{};
        BCRYPT_INIT_AUTH_MODE_INFO(authInfo);
        authInfo.pbNonce = const_cast<PUCHAR>(nonce.data());
        authInfo.cbNonce = static_cast<ULONG>(nonce.size());
        authInfo.pbAuthData = (aad && aadLen > 0) ? const_cast<PUCHAR>(aad) : nullptr;
        authInfo.cbAuthData = static_cast<ULONG>(aadLen);
        authInfo.pbTag = out.tag.data();
        authInfo.cbTag = static_cast<ULONG>(out.tag.size());

        ULONG cbResult = 0;
        NTSTATUS st = ::BCryptEncrypt(
            symKey.h,
            (plaintext && plaintextLen > 0) ? const_cast<PUCHAR>(plaintext) : &dummy,
            static_cast<ULONG>(plaintextLen),
            &authInfo,
            nullptr,
            0,
            plaintextLen > 0 ? out.ciphertext.data() : &dummy,
            static_cast<ULONG>(plaintextLen),
            &cbResult,
            0);
        if (st != 0 || cbResult != plaintextLen)
        {
            return std::nullopt;
        }
        return out;
    }

    std::optional<std::vector<uint8_t>> Aes256GcmOpen(
        std::array<uint8_t, 32> const& key,
        std::array<uint8_t, PeerProtocol::kGcmNonceBytes> const& nonce,
        uint8_t const* aad,
        size_t aadLen,
        uint8_t const* ciphertext,
        size_t ciphertextLen,
        std::array<uint8_t, PeerProtocol::kGcmTagBytes> const& tag)
    {
        AlgHandle alg;
        if (::BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0)
        {
            return std::nullopt;
        }
        if (::BCryptSetProperty(
                alg.h,
                BCRYPT_CHAINING_MODE,
                reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                sizeof(BCRYPT_CHAIN_MODE_GCM),
                0) != 0)
        {
            return std::nullopt;
        }

        KeyHandle symKey;
        if (::BCryptGenerateSymmetricKey(
                alg.h,
                &symKey.h,
                nullptr,
                0,
                const_cast<PUCHAR>(key.data()),
                static_cast<ULONG>(key.size()),
                0) != 0)
        {
            return std::nullopt;
        }

        std::vector<uint8_t> plain(ciphertextLen);
        uint8_t dummy = 0;

        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authInfo{};
        BCRYPT_INIT_AUTH_MODE_INFO(authInfo);
        authInfo.pbNonce = const_cast<PUCHAR>(nonce.data());
        authInfo.cbNonce = static_cast<ULONG>(nonce.size());
        authInfo.pbAuthData = (aad && aadLen > 0) ? const_cast<PUCHAR>(aad) : nullptr;
        authInfo.cbAuthData = static_cast<ULONG>(aadLen);
        authInfo.pbTag = const_cast<PUCHAR>(tag.data());
        authInfo.cbTag = static_cast<ULONG>(tag.size());

        ULONG cbResult = 0;
        NTSTATUS st = ::BCryptDecrypt(
            symKey.h,
            (ciphertext && ciphertextLen > 0) ? const_cast<PUCHAR>(ciphertext) : &dummy,
            static_cast<ULONG>(ciphertextLen),
            &authInfo,
            nullptr,
            0,
            ciphertextLen > 0 ? plain.data() : &dummy,
            static_cast<ULONG>(ciphertextLen),
            &cbResult,
            0);
        if (st != 0 || cbResult != ciphertextLen)
        {
            return std::nullopt;
        }
        return plain;
    }
} // namespace PeerCrypto

#else // Non-Windows host (macOS unit testing: portable AES-256-GCM + Security.framework P-256)

#include <random>
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#endif

namespace PeerCrypto
{
    namespace
    {
        // =====================================================================
        // 自包含参考 AES-256-GCM 实现（仅用于非 Windows 宿主的黄金向量单元测试）
        // =====================================================================
        constexpr uint8_t kSbox[256] = {
            0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
            0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
            0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
            0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
            0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
            0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
            0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
            0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
            0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
            0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
            0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
            0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
            0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
            0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
            0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
            0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
        };

        inline uint8_t XTime(uint8_t x) noexcept
        {
            return static_cast<uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1Bu : 0x00u));
        }

        struct Aes256Key
        {
            uint32_t rk[60]{};

            explicit Aes256Key(std::array<uint8_t, 32> const& key) noexcept
            {
                static constexpr uint32_t rcon[8] = {
                    0x01000000u, 0x02000000u, 0x04000000u, 0x08000000u,
                    0x10000000u, 0x20000000u, 0x40000000u, 0x80000000u
                };
                for (int i = 0; i < 8; ++i)
                {
                    rk[i] = PeerProtocol::ReadBe32(key.data() + i * 4);
                }
                auto subWord = [](uint32_t w) noexcept -> uint32_t {
                    return (static_cast<uint32_t>(kSbox[(w >> 24) & 0xFFu]) << 24)
                        | (static_cast<uint32_t>(kSbox[(w >> 16) & 0xFFu]) << 16)
                        | (static_cast<uint32_t>(kSbox[(w >> 8) & 0xFFu]) << 8)
                        | static_cast<uint32_t>(kSbox[w & 0xFFu]);
                };
                for (int i = 8; i < 60; ++i)
                {
                    uint32_t temp = rk[i - 1];
                    if ((i % 8) == 0)
                    {
                        temp = subWord((temp << 8) | (temp >> 24)) ^ rcon[(i / 8) - 1];
                    }
                    else if ((i % 8) == 4)
                    {
                        temp = subWord(temp);
                    }
                    rk[i] = rk[i - 8] ^ temp;
                }
            }

            void EncryptBlock(uint8_t const in[16], uint8_t out[16]) const noexcept
            {
                uint8_t s[16]{};
                std::memcpy(s, in, 16);

                auto addRoundKey = [&](int round) noexcept {
                    for (int c = 0; c < 4; ++c)
                    {
                        uint32_t w = rk[round * 4 + c];
                        s[c * 4 + 0] ^= static_cast<uint8_t>((w >> 24) & 0xFFu);
                        s[c * 4 + 1] ^= static_cast<uint8_t>((w >> 16) & 0xFFu);
                        s[c * 4 + 2] ^= static_cast<uint8_t>((w >> 8) & 0xFFu);
                        s[c * 4 + 3] ^= static_cast<uint8_t>(w & 0xFFu);
                    }
                };

                addRoundKey(0);
                for (int round = 1; round <= 14; ++round)
                {
                    for (int i = 0; i < 16; ++i) s[i] = kSbox[s[i]];

                    // ShiftRows
                    uint8_t t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
                    std::swap(s[2], s[10]); std::swap(s[6], s[14]);
                    t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;

                    if (round < 14)
                    {
                        // MixColumns
                        for (int c = 0; c < 4; ++c)
                        {
                            uint8_t a0 = s[c * 4 + 0];
                            uint8_t a1 = s[c * 4 + 1];
                            uint8_t a2 = s[c * 4 + 2];
                            uint8_t a3 = s[c * 4 + 3];
                            uint8_t u = static_cast<uint8_t>(a0 ^ a1 ^ a2 ^ a3);
                            s[c * 4 + 0] = static_cast<uint8_t>(a0 ^ u ^ XTime(static_cast<uint8_t>(a0 ^ a1)));
                            s[c * 4 + 1] = static_cast<uint8_t>(a1 ^ u ^ XTime(static_cast<uint8_t>(a1 ^ a2)));
                            s[c * 4 + 2] = static_cast<uint8_t>(a2 ^ u ^ XTime(static_cast<uint8_t>(a2 ^ a3)));
                            s[c * 4 + 3] = static_cast<uint8_t>(a3 ^ u ^ XTime(static_cast<uint8_t>(a3 ^ a0)));
                        }
                    }
                    addRoundKey(round);
                }
                std::memcpy(out, s, 16);
            }
        };

        void Gf128Mul(uint8_t const X[16], uint8_t const Y[16], uint8_t Z[16]) noexcept
        {
            uint8_t V[16]{};
            std::memcpy(V, Y, 16);
            std::memset(Z, 0, 16);

            for (int i = 0; i < 128; ++i)
            {
                if ((X[i / 8] >> (7 - (i % 8))) & 1u)
                {
                    for (int k = 0; k < 16; ++k) Z[k] ^= V[k];
                }
                bool lsb = (V[15] & 1u) != 0;
                for (int k = 15; k > 0; --k)
                {
                    V[k] = static_cast<uint8_t>((V[k] >> 1) | ((V[k - 1] & 1u) << 7));
                }
                V[0] >>= 1;
                if (lsb) V[0] ^= 0xE1u;
            }
        }

        void GhashUpdate(uint8_t const H[16], uint8_t Y[16], uint8_t const* data, size_t len) noexcept
        {
            size_t offset = 0;
            while (offset < len)
            {
                uint8_t block[16]{};
                size_t chunk = std::min<size_t>(16, len - offset);
                std::memcpy(block, data + offset, chunk);
                for (int i = 0; i < 16; ++i) Y[i] ^= block[i];
                uint8_t nextY[16]{};
                Gf128Mul(Y, H, nextY);
                std::memcpy(Y, nextY, 16);
                offset += chunk;
            }
        }

        void ComputeGcmTag(
            Aes256Key const& aes,
            uint8_t const H[16],
            uint8_t const j0[16],
            uint8_t const* aad,
            size_t aadLen,
            uint8_t const* ciphertext,
            size_t ciphertextLen,
            std::array<uint8_t, 16>& outTag) noexcept
        {
            uint8_t S[16]{};
            if (aad && aadLen > 0) GhashUpdate(H, S, aad, aadLen);
            if (ciphertext && ciphertextLen > 0) GhashUpdate(H, S, ciphertext, ciphertextLen);
            uint8_t lenBlock[16]{};
            PeerProtocol::WriteBe64(lenBlock + 0, static_cast<uint64_t>(aadLen) * 8u);
            PeerProtocol::WriteBe64(lenBlock + 8, static_cast<uint64_t>(ciphertextLen) * 8u);
            GhashUpdate(H, S, lenBlock, 16);

            uint8_t encJ0[16]{};
            aes.EncryptBlock(j0, encJ0);
            for (int i = 0; i < 16; ++i) outTag[i] = static_cast<uint8_t>(S[i] ^ encJ0[i]);
        }

        void GctrCrypt(
            Aes256Key const& aes,
            uint8_t const j0[16],
            uint8_t const* in,
            size_t len,
            uint8_t* out) noexcept
        {
            uint8_t counter[16]{};
            std::memcpy(counter, j0, 16);
            auto inc32 = [&]() noexcept {
                uint32_t c = PeerProtocol::ReadBe32(counter + 12) + 1u;
                PeerProtocol::WriteBe32(counter + 12, c);
            };

            size_t offset = 0;
            while (offset < len)
            {
                inc32();
                uint8_t ks[16]{};
                aes.EncryptBlock(counter, ks);
                size_t chunk = std::min<size_t>(16, len - offset);
                for (size_t i = 0; i < chunk; ++i)
                {
                    out[offset + i] = static_cast<uint8_t>(in[offset + i] ^ ks[i]);
                }
                offset += chunk;
            }
        }

#ifdef __APPLE__
        // 将 ASN.1 DER ECDSA 签名转换为 64B raw r_be || s_be
        std::optional<std::array<uint8_t, 64>> DerSigToRaw64(uint8_t const* der, size_t len) noexcept
        {
            if (!der || len < 8 || der[0] != 0x30) return std::nullopt;
            size_t pos = 2;
            if (der[1] & 0x80u) pos = 2 + (der[1] & 0x7Fu);
            std::array<uint8_t, 64> out{};
            for (int part = 0; part < 2; ++part)
            {
                if (pos + 2 > len || der[pos] != 0x02) return std::nullopt;
                size_t intLen = der[pos + 1];
                pos += 2;
                if (pos + intLen > len) return std::nullopt;
                uint8_t const* ptr = der + pos;
                size_t actualLen = intLen;
                while (actualLen > 0 && *ptr == 0x00) { ++ptr; --actualLen; }
                if (actualLen > 32) return std::nullopt;
                std::memcpy(out.data() + part * 32 + (32 - actualLen), ptr, actualLen);
                pos += intLen;
            }
            return out;
        }

        // 将 64B raw r_be || s_be 转换为 ASN.1 DER 供 SecKeyVerifySignature 使用
        std::vector<uint8_t> Raw64ToDerSig(std::array<uint8_t, 64> const& raw)
        {
            auto encodeInt = [](uint8_t const* p, std::vector<uint8_t>& dst) {
                size_t i = 0;
                while (i < 31 && p[i] == 0) ++i;
                bool needPad = (p[i] & 0x80u) != 0;
                size_t len = (32 - i) + (needPad ? 1 : 0);
                dst.push_back(0x02);
                dst.push_back(static_cast<uint8_t>(len));
                if (needPad) dst.push_back(0x00);
                dst.insert(dst.end(), p + i, p + 32);
            };
            std::vector<uint8_t> body;
            encodeInt(raw.data(), body);
            encodeInt(raw.data() + 32, body);
            std::vector<uint8_t> der;
            der.push_back(0x30);
            der.push_back(static_cast<uint8_t>(body.size()));
            der.insert(der.end(), body.begin(), body.end());
            return der;
        }
#endif
    } // namespace

    bool GenerateRandomBytes(uint8_t* out, size_t len) noexcept
    {
        if (!out || len == 0) return len == 0;
        std::random_device rd;
        for (size_t i = 0; i < len; ++i)
        {
            out[i] = static_cast<uint8_t>(rd() & 0xFFu);
        }
        return true;
    }

    std::optional<P256KeyPair> GenerateP256KeyPair()
    {
#ifdef __APPLE__
        CFStringRef keys[] = { kSecAttrKeyType, kSecAttrKeySizeInBits };
        int bits = 256;
        CFNumberRef bitsNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits);
        CFTypeRef vals[] = { kSecAttrKeyTypeECSECPrimeRandom, bitsNum };
        CFDictionaryRef attrs = CFDictionaryCreate(
            kCFAllocatorDefault,
            reinterpret_cast<void const**>(keys),
            reinterpret_cast<void const**>(vals),
            2,
            &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        CFRelease(bitsNum);

        CFErrorRef err = nullptr;
        SecKeyRef priv = SecKeyCreateRandomKey(attrs, &err);
        CFRelease(attrs);
        if (err) CFRelease(err);
        if (!priv) return std::nullopt;

        CFDataRef privData = SecKeyCopyExternalRepresentation(priv, &err);
        CFRelease(priv);
        if (err) CFRelease(err);
        if (!privData) return std::nullopt;

        // Apple X9.63 private key format: 0x04 || X(32) || Y(32) || d(32) = 97 bytes
        std::optional<P256KeyPair> result;
        if (CFDataGetLength(privData) == 97)
        {
            uint8_t const* bytes = CFDataGetBytePtr(privData);
            P256KeyPair kp{};
            std::memcpy(kp.publicKeyX963.data(), bytes, 65);
            std::memcpy(kp.privateKeyRaw.data(), bytes + 65, 32);
            result = kp;
        }
        CFRelease(privData);
        return result;
#else
        return std::nullopt;
#endif
    }

    std::optional<std::array<uint8_t, 32>> ComputeEcdhSharedSecretBe32(
        P256KeyPair const& localKeyPair,
        std::array<uint8_t, PeerProtocol::kX963PublicKeyBytes> const& peerPublicX963)
    {
#ifdef __APPLE__
        std::array<uint8_t, 97> privX963{};
        std::memcpy(privX963.data(), localKeyPair.publicKeyX963.data(), 65);
        std::memcpy(privX963.data() + 65, localKeyPair.privateKeyRaw.data(), 32);

        auto makeKey = [](uint8_t const* bytes, size_t len, CFStringRef keyClass) -> SecKeyRef {
            CFStringRef keys[] = { kSecAttrKeyType, kSecAttrKeyClass, kSecAttrKeySizeInBits };
            int bits = 256;
            CFNumberRef bitsNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits);
            CFTypeRef vals[] = { kSecAttrKeyTypeECSECPrimeRandom, keyClass, bitsNum };
            CFDictionaryRef attrs = CFDictionaryCreate(
                kCFAllocatorDefault,
                reinterpret_cast<void const**>(keys),
                reinterpret_cast<void const**>(vals),
                3,
                &kCFTypeDictionaryKeyCallBacks,
                &kCFTypeDictionaryValueCallBacks);
            CFRelease(bitsNum);
            CFDataRef data = CFDataCreate(kCFAllocatorDefault, bytes, static_cast<CFIndex>(len));
            CFErrorRef err = nullptr;
            SecKeyRef key = SecKeyCreateWithData(data, attrs, &err);
            if (err) CFRelease(err);
            CFRelease(data);
            CFRelease(attrs);
            return key;
        };

        SecKeyRef privKey = makeKey(privX963.data(), privX963.size(), kSecAttrKeyClassPrivate);
        SecKeyRef pubKey = makeKey(peerPublicX963.data(), peerPublicX963.size(), kSecAttrKeyClassPublic);
        if (!privKey || !pubKey)
        {
            if (privKey) CFRelease(privKey);
            if (pubKey) CFRelease(pubKey);
            return std::nullopt;
        }

        CFDictionaryRef params = CFDictionaryCreate(
            kCFAllocatorDefault, nullptr, nullptr, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFErrorRef err = nullptr;
        CFDataRef shared = SecKeyCopyKeyExchangeResult(
            privKey,
            kSecKeyAlgorithmECDHKeyExchangeStandard,
            pubKey,
            params,
            &err);
        CFRelease(params);
        CFRelease(privKey);
        CFRelease(pubKey);
        if (err) CFRelease(err);
        if (!shared) return std::nullopt;

        std::optional<std::array<uint8_t, 32>> out;
        if (CFDataGetLength(shared) == 32)
        {
            std::array<uint8_t, 32> be{};
            std::memcpy(be.data(), CFDataGetBytePtr(shared), 32);
            out = be;
        }
        CFRelease(shared);
        return out;
#else
        (void)localKeyPair;
        (void)peerPublicX963;
        return std::nullopt;
#endif
    }

    std::optional<std::array<uint8_t, PeerProtocol::kRawSignatureBytes>> EcdsaSignRaw64(
        P256KeyPair const& localIdentity,
        uint8_t const* message,
        size_t messageLen)
    {
#ifdef __APPLE__
        std::array<uint8_t, 97> privX963{};
        std::memcpy(privX963.data(), localIdentity.publicKeyX963.data(), 65);
        std::memcpy(privX963.data() + 65, localIdentity.privateKeyRaw.data(), 32);

        CFStringRef keys[] = { kSecAttrKeyType, kSecAttrKeyClass, kSecAttrKeySizeInBits };
        int bits = 256;
        CFNumberRef bitsNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits);
        CFTypeRef vals[] = { kSecAttrKeyTypeECSECPrimeRandom, kSecAttrKeyClassPrivate, bitsNum };
        CFDictionaryRef attrs = CFDictionaryCreate(
            kCFAllocatorDefault,
            reinterpret_cast<void const**>(keys),
            reinterpret_cast<void const**>(vals),
            3,
            &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        CFRelease(bitsNum);
        CFDataRef keyData = CFDataCreate(kCFAllocatorDefault, privX963.data(), 97);
        CFErrorRef err = nullptr;
        SecKeyRef privKey = SecKeyCreateWithData(keyData, attrs, &err);
        CFRelease(keyData);
        CFRelease(attrs);
        if (err) CFRelease(err);
        if (!privKey) return std::nullopt;

        CFDataRef msgData = CFDataCreate(kCFAllocatorDefault, message, static_cast<CFIndex>(messageLen));
        CFDataRef sigDer = SecKeyCreateSignature(
            privKey, kSecKeyAlgorithmECDSASignatureMessageX962SHA256, msgData, &err);
        CFRelease(msgData);
        CFRelease(privKey);
        if (err) CFRelease(err);
        if (!sigDer) return std::nullopt;

        auto raw64 = DerSigToRaw64(CFDataGetBytePtr(sigDer), static_cast<size_t>(CFDataGetLength(sigDer)));
        CFRelease(sigDer);
        return raw64;
#else
        (void)localIdentity;
        (void)message;
        (void)messageLen;
        return std::nullopt;
#endif
    }

    bool EcdsaVerifyRaw64(
        std::array<uint8_t, PeerProtocol::kX963PublicKeyBytes> const& peerIdentityX963,
        uint8_t const* message,
        size_t messageLen,
        std::array<uint8_t, PeerProtocol::kRawSignatureBytes> const& rawSig64)
    {
#ifdef __APPLE__
        CFStringRef keys[] = { kSecAttrKeyType, kSecAttrKeyClass, kSecAttrKeySizeInBits };
        int bits = 256;
        CFNumberRef bitsNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits);
        CFTypeRef vals[] = { kSecAttrKeyTypeECSECPrimeRandom, kSecAttrKeyClassPublic, bitsNum };
        CFDictionaryRef attrs = CFDictionaryCreate(
            kCFAllocatorDefault,
            reinterpret_cast<void const**>(keys),
            reinterpret_cast<void const**>(vals),
            3,
            &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        CFRelease(bitsNum);
        CFDataRef keyData = CFDataCreate(kCFAllocatorDefault, peerIdentityX963.data(), 65);
        CFErrorRef err = nullptr;
        SecKeyRef pubKey = SecKeyCreateWithData(keyData, attrs, &err);
        CFRelease(keyData);
        CFRelease(attrs);
        if (err) CFRelease(err);
        if (!pubKey) return false;

        auto der = Raw64ToDerSig(rawSig64);
        CFDataRef msgData = CFDataCreate(kCFAllocatorDefault, message, static_cast<CFIndex>(messageLen));
        CFDataRef sigData = CFDataCreate(kCFAllocatorDefault, der.data(), static_cast<CFIndex>(der.size()));
        bool ok = SecKeyVerifySignature(
            pubKey, kSecKeyAlgorithmECDSASignatureMessageX962SHA256, msgData, sigData, &err);
        if (err) CFRelease(err);
        CFRelease(sigData);
        CFRelease(msgData);
        CFRelease(pubKey);
        return ok;
#else
        (void)peerIdentityX963;
        (void)message;
        (void)messageLen;
        (void)rawSig64;
        return false;
#endif
    }

    std::optional<GcmSealedOutput> Aes256GcmSeal(
        std::array<uint8_t, 32> const& key,
        std::array<uint8_t, PeerProtocol::kGcmNonceBytes> const& nonce,
        uint8_t const* aad,
        size_t aadLen,
        uint8_t const* plaintext,
        size_t plaintextLen)
    {
        Aes256Key aes(key);
        uint8_t zero[16]{};
        uint8_t H[16]{};
        aes.EncryptBlock(zero, H);

        uint8_t j0[16]{};
        std::memcpy(j0, nonce.data(), 12);
        j0[15] = 1;

        GcmSealedOutput out{};
        out.ciphertext.resize(plaintextLen);
        if (plaintextLen > 0)
        {
            GctrCrypt(aes, j0, plaintext, plaintextLen, out.ciphertext.data());
        }
        ComputeGcmTag(aes, H, j0, aad, aadLen, out.ciphertext.data(), plaintextLen, out.tag);
        return out;
    }

    std::optional<std::vector<uint8_t>> Aes256GcmOpen(
        std::array<uint8_t, 32> const& key,
        std::array<uint8_t, PeerProtocol::kGcmNonceBytes> const& nonce,
        uint8_t const* aad,
        size_t aadLen,
        uint8_t const* ciphertext,
        size_t ciphertextLen,
        std::array<uint8_t, PeerProtocol::kGcmTagBytes> const& tag)
    {
        Aes256Key aes(key);
        uint8_t zero[16]{};
        uint8_t H[16]{};
        aes.EncryptBlock(zero, H);

        uint8_t j0[16]{};
        std::memcpy(j0, nonce.data(), 12);
        j0[15] = 1;

        std::array<uint8_t, 16> expectedTag{};
        ComputeGcmTag(aes, H, j0, aad, aadLen, ciphertext, ciphertextLen, expectedTag);
        if (!PeerProtocol::ConstantTimeEqual(expectedTag.data(), tag.data(), 16))
        {
            return std::nullopt;
        }

        std::vector<uint8_t> plain(ciphertextLen);
        if (ciphertextLen > 0)
        {
            GctrCrypt(aes, j0, ciphertext, ciphertextLen, plain.data());
        }
        return plain;
    }
} // namespace PeerCrypto

#endif // _WIN32

// =========================================================================
// 跨平台公共辅助（Nonce / 6 位配对码 / UUID v4）
// =========================================================================
namespace PeerCrypto
{
    std::array<uint8_t, 16> GenerateNonce16()
    {
        std::array<uint8_t, 16> n{};
        GenerateRandomBytes(n.data(), n.size());
        return n;
    }

    std::string GenerateSixDigitPairingCode()
    {
        uint32_t raw = 0;
        GenerateRandomBytes(reinterpret_cast<uint8_t*>(&raw), sizeof(raw));
        uint32_t code = raw % 1000000u;
        char buf[8]{};
        std::snprintf(buf, sizeof(buf), "%06u", code);
        return std::string(buf);
    }

    std::string GenerateUuidV4()
    {
        std::array<uint8_t, 16> b{};
        GenerateRandomBytes(b.data(), b.size());
        b[6] = static_cast<uint8_t>((b[6] & 0x0Fu) | 0x40u);
        b[8] = static_cast<uint8_t>((b[8] & 0x3Fu) | 0x80u);
        char buf[40]{};
        std::snprintf(
            buf,
            sizeof(buf),
            "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
            b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
            b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
        return std::string(buf);
    }
} // namespace PeerCrypto
