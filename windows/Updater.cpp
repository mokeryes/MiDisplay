#include "Updater.h"

#include "AppLogger.h"
#include "BleProtocol.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <exdisp.h>
#include <oleauto.h>
#include <servprov.h>
#include <shldisp.h>
#include <shlobj.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "shell32.lib")
#endif

namespace fs = std::filesystem;

namespace MiDisplay::Updater
{
    namespace
    {
        using BleProtocol::Detail::JsonReader;
        using BleProtocol::Detail::JsonValue;

        std::string ToLowerAscii(std::string_view text)
        {
            std::string out(text);
            for (auto& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            return out;
        }

        bool StartsWithNoCase(std::string_view text, std::string_view prefix)
        {
            if (text.size() < prefix.size()) return false;
            for (std::size_t i = 0; i < prefix.size(); ++i)
            {
                if (std::tolower(static_cast<unsigned char>(text[i])) !=
                    std::tolower(static_cast<unsigned char>(prefix[i])))
                    return false;
            }
            return true;
        }

        bool EndsWithNoCase(std::string_view text, std::string_view suffix)
        {
            if (text.size() < suffix.size()) return false;
            return StartsWithNoCase(text.substr(text.size() - suffix.size()), suffix);
        }

        bool EqualsNoCase(std::string_view a, std::string_view b)
        {
            return a.size() == b.size() && StartsWithNoCase(a, b);
        }

        std::string_view Trim(std::string_view text)
        {
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
            return text;
        }

        bool AllDigits(std::string_view text)
        {
            if (text.empty()) return false;
            return std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
        }

        std::optional<int> ParseNumberPart(std::string_view text)
        {
            if (!AllDigits(text) || text.size() > 9) return std::nullopt;
            int value = 0;
            for (char c : text) value = value * 10 + (c - '0');
            return value;
        }

        // 不处理任何前缀：<major>.<minor>.<patch>[-prerelease][+build]
        std::optional<SemVer> ParseCoreSemVer(std::string_view text)
        {
            text = Trim(text);
            if (auto plus = text.find('+'); plus != std::string_view::npos) text = text.substr(0, plus);

            std::string prerelease;
            if (auto dash = text.find('-'); dash != std::string_view::npos)
            {
                auto pre = text.substr(dash + 1);
                text = text.substr(0, dash);
                if (pre.empty()) return std::nullopt;
                // 标识符：非空、仅 [0-9A-Za-z-]，以 '.' 分隔
                std::size_t start = 0;
                while (start <= pre.size())
                {
                    auto dot = pre.find('.', start);
                    auto ident = pre.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
                    if (ident.empty()) return std::nullopt;
                    for (char c : ident)
                    {
                        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-') return std::nullopt;
                    }
                    if (dot == std::string_view::npos) break;
                    start = dot + 1;
                }
                prerelease = std::string(pre);
            }

            std::array<int, 3> parts{};
            std::size_t start = 0;
            for (int i = 0; i < 3; ++i)
            {
                auto dot = text.find('.', start);
                bool last = (i == 2);
                if (last != (dot == std::string_view::npos)) return std::nullopt;
                auto piece = text.substr(start, last ? std::string_view::npos : dot - start);
                auto n = ParseNumberPart(piece);
                if (!n) return std::nullopt;
                parts[static_cast<std::size_t>(i)] = *n;
                if (!last) start = dot + 1;
            }

            SemVer v;
            v.major = parts[0];
            v.minor = parts[1];
            v.patch = parts[2];
            v.prerelease = std::move(prerelease);
            return v;
        }

        int ComparePrerelease(std::string_view a, std::string_view b)
        {
            // 空 = 正式版，优先级高于任何预发布
            if (a.empty() && b.empty()) return 0;
            if (a.empty()) return 1;
            if (b.empty()) return -1;

            std::size_t ia = 0, ib = 0;
            while (true)
            {
                bool endA = ia > a.size();
                bool endB = ib > b.size();
                if (endA && endB) return 0;
                if (endA) return -1;
                if (endB) return 1;

                auto da = a.find('.', ia);
                auto db = b.find('.', ib);
                auto pa = a.substr(ia, da == std::string_view::npos ? std::string_view::npos : da - ia);
                auto pb = b.substr(ib, db == std::string_view::npos ? std::string_view::npos : db - ib);

                bool numA = AllDigits(pa), numB = AllDigits(pb);
                int cmp = 0;
                if (numA && numB)
                {
                    // 去前导零后先比长度再比字典序，避免溢出
                    auto na = pa.substr(std::min(pa.find_first_not_of('0'), pa.size() - 1));
                    auto nb = pb.substr(std::min(pb.find_first_not_of('0'), pb.size() - 1));
                    if (na.size() != nb.size()) cmp = na.size() < nb.size() ? -1 : 1;
                    else cmp = na.compare(nb) < 0 ? -1 : (na.compare(nb) > 0 ? 1 : 0);
                }
                else if (numA != numB)
                {
                    cmp = numA ? -1 : 1; // 数字标识符 < 字母标识符
                }
                else
                {
                    cmp = pa.compare(pb) < 0 ? -1 : (pa.compare(pb) > 0 ? 1 : 0);
                }
                if (cmp != 0) return cmp;

                ia = (da == std::string_view::npos) ? a.size() + 1 : da + 1;
                ib = (db == std::string_view::npos) ? b.size() + 1 : db + 1;
            }
        }

        std::string const* FindString(JsonValue const& obj, std::string_view key)
        {
            auto const* node = obj.Find(key);
            if (node && node->type == JsonValue::Type::String) return &node->strVal;
            return nullptr;
        }

        bool FindBool(JsonValue const& obj, std::string_view key)
        {
            auto const* node = obj.Find(key);
            return node && node->type == JsonValue::Type::Bool && node->boolVal;
        }

        bool IsHex64(std::string_view text)
        {
            if (text.size() != 64) return false;
            return std::all_of(text.begin(), text.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
        }

        std::string_view BaseName(std::string_view path)
        {
            auto pos = path.find_last_of("/\\");
            return pos == std::string_view::npos ? path : path.substr(pos + 1);
        }

        // ---------------------------------------------------------------- 纯 C++ SHA-256
        class Sha256
        {
        public:
            void Update(void const* data, std::size_t size)
            {
                auto const* p = static_cast<std::uint8_t const*>(data);
                m_total += size;
                while (size > 0)
                {
                    std::size_t take = std::min<std::size_t>(size, 64 - m_fill);
                    std::memcpy(m_block.data() + m_fill, p, take);
                    m_fill += take;
                    p += take;
                    size -= take;
                    if (m_fill == 64)
                    {
                        Transform(m_block.data());
                        m_fill = 0;
                    }
                }
            }

            std::string FinalHex()
            {
                std::uint64_t bits = m_total * 8;
                std::uint8_t pad = 0x80;
                Update(&pad, 1);
                std::uint8_t zero = 0;
                while (m_fill != 56) Update(&zero, 1);
                std::array<std::uint8_t, 8> len{};
                for (int i = 0; i < 8; ++i) len[static_cast<std::size_t>(7 - i)] = static_cast<std::uint8_t>(bits >> (8 * i));
                Update(len.data(), 8);

                static constexpr char kHex[] = "0123456789abcdef";
                std::string out;
                out.reserve(64);
                for (auto word : m_state)
                {
                    for (int shift = 24; shift >= 0; shift -= 8)
                    {
                        auto byte = static_cast<std::uint8_t>(word >> shift);
                        out.push_back(kHex[byte >> 4]);
                        out.push_back(kHex[byte & 0xF]);
                    }
                }
                return out;
            }

        private:
            static std::uint32_t Rotr(std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

            void Transform(std::uint8_t const* block)
            {
                static constexpr std::uint32_t K[64] = {
                    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
                    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
                    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
                    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
                    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
                    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
                    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
                    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };

                std::uint32_t w[64];
                for (int i = 0; i < 16; ++i)
                {
                    w[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24) | (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16) |
                        (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8) | static_cast<std::uint32_t>(block[i * 4 + 3]);
                }
                for (int i = 16; i < 64; ++i)
                {
                    auto s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
                    auto s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
                    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
                }

                auto a = m_state[0], b = m_state[1], c = m_state[2], d = m_state[3];
                auto e = m_state[4], f = m_state[5], g = m_state[6], h = m_state[7];
                for (int i = 0; i < 64; ++i)
                {
                    auto S1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
                    auto ch = (e & f) ^ (~e & g);
                    auto t1 = h + S1 + ch + K[i] + w[i];
                    auto S0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
                    auto maj = (a & b) ^ (a & c) ^ (b & c);
                    auto t2 = S0 + maj;
                    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
                }
                m_state[0] += a; m_state[1] += b; m_state[2] += c; m_state[3] += d;
                m_state[4] += e; m_state[5] += f; m_state[6] += g; m_state[7] += h;
            }

            std::array<std::uint32_t, 8> m_state{ 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
            std::array<std::uint8_t, 64> m_block{};
            std::size_t m_fill{ 0 };
            std::uint64_t m_total{ 0 };
        };

        std::optional<std::string> Sha256HexOfFilePortable(fs::path const& file)
        {
            std::ifstream in(file, std::ios::binary);
            if (!in) return std::nullopt;
            Sha256 hasher;
            std::vector<char> buffer(64 * 1024);
            while (in)
            {
                in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                auto got = in.gcount();
                if (got > 0) hasher.Update(buffer.data(), static_cast<std::size_t>(got));
            }
            if (in.bad()) return std::nullopt;
            return hasher.FinalHex();
        }
    }

    // ================================================================== SemVer

    std::string SemVer::ToString() const
    {
        std::string s = std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
        if (!prerelease.empty()) s += "-" + prerelease;
        return s;
    }

    int SemVer::Compare(SemVer const& other) const noexcept
    {
        if (major != other.major) return major < other.major ? -1 : 1;
        if (minor != other.minor) return minor < other.minor ? -1 : 1;
        if (patch != other.patch) return patch < other.patch ? -1 : 1;
        return ComparePrerelease(prerelease, other.prerelease);
    }

    std::optional<SemVer> ParseSemVer(std::string_view raw)
    {
        auto text = Trim(raw);
        if (StartsWithNoCase(text, "windows-v")) text.remove_prefix(9);
        else if (StartsWithNoCase(text, "macos-v")) text.remove_prefix(7);
        else if (!text.empty() && (text.front() == 'v' || text.front() == 'V')) text.remove_prefix(1);
        return ParseCoreSemVer(text);
    }

    std::optional<SemVer> ParseWindowsReleaseTag(std::string_view tagName)
    {
        auto text = Trim(tagName);
        if (StartsWithNoCase(text, "windows-v")) return ParseCoreSemVer(text.substr(9));
        if (!text.empty() && (text.front() == 'v' || text.front() == 'V')) return ParseCoreSemVer(text.substr(1));
        return std::nullopt; // macos-v* / android-v* / 无前缀等一律忽略
    }

    // ================================================================== GitHub Release

    bool IsWindowsInstallerAssetName(std::string_view name)
    {
        constexpr std::string_view kPrefix = "midisplay-";
        constexpr std::string_view kSuffix = "-windows-x64-setup.exe";
        return name.size() > kPrefix.size() + kSuffix.size() && StartsWithNoCase(name, kPrefix) &&
            EndsWithNoCase(name, kSuffix);
    }

    bool IsWindowsChecksumAssetName(std::string_view name)
    {
        constexpr std::string_view kPrefix = "midisplay-";
        constexpr std::string_view kSuffix = "-windows-x64-sha256sums.txt";
        return name.size() > kPrefix.size() + kSuffix.size() && StartsWithNoCase(name, kPrefix) &&
            EndsWithNoCase(name, kSuffix);
    }

    namespace
    {
        // 解析单个 release；不符合条件返回 nullopt
        std::optional<ReleaseAssetInfo> ParseOneRelease(JsonValue const& release)
        {
            if (release.type != JsonValue::Type::Object) return std::nullopt;
            if (FindBool(release, "draft") || FindBool(release, "prerelease")) return std::nullopt;

            auto const* tag = FindString(release, "tag_name");
            if (!tag) return std::nullopt;
            auto version = ParseWindowsReleaseTag(*tag);
            if (!version || version->IsPrerelease()) return std::nullopt;

            auto const* assets = release.Find("assets");
            if (!assets || assets->type != JsonValue::Type::Array) return std::nullopt;

            ReleaseAssetInfo info;
            info.version = *version;
            info.tagName = *tag;
            if (auto const* url = FindString(release, "html_url")) info.releasePageUrl = *url;
            if (info.releasePageUrl.empty()) info.releasePageUrl = std::string(kFallbackReleasePage);
            if (auto const* body = FindString(release, "body")) info.releaseNotes = *body;

            bool haveInstaller = false;
            bool haveSpecificSums = false;
            for (auto const& asset : assets->arrayVal)
            {
                if (asset.type != JsonValue::Type::Object) continue;
                auto const* name = FindString(asset, "name");
                auto const* url = FindString(asset, "browser_download_url");
                if (!name || !url || url->empty()) continue;

                if (!haveInstaller && IsWindowsInstallerAssetName(*name))
                {
                    haveInstaller = true;
                    info.installerName = *name;
                    info.installerUrl = *url;
                    auto const* sizeNode = asset.Find("size");
                    if (sizeNode && sizeNode->type == JsonValue::Type::Int && sizeNode->intVal > 0)
                        info.installerSize = static_cast<std::uint64_t>(sizeNode->intVal);
                }
                else if (!haveSpecificSums && IsWindowsChecksumAssetName(*name))
                {
                    haveSpecificSums = true;
                    info.checksumName = *name;
                    info.checksumUrl = *url;
                }
                else if (!haveSpecificSums && info.checksumUrl.empty() && EqualsNoCase(*name, "sha256sums.txt"))
                {
                    info.checksumName = *name;
                    info.checksumUrl = *url;
                }
            }
            if (!haveInstaller) return std::nullopt;
            return info;
        }
    }

    UpdateCheckResult ParseLatestReleaseJson(std::string_view jsonBody, SemVer const& currentVersion)
    {
        UpdateCheckResult result;
        result.currentVersion = currentVersion.ToString();

        JsonReader reader(jsonBody);
        auto doc = reader.ParseDocument();
        if (!doc || (doc->type != JsonValue::Type::Array && doc->type != JsonValue::Type::Object))
        {
            result.status = UpdateStatus::InvalidJson;
            return result;
        }

        std::optional<ReleaseAssetInfo> best;
        auto consider = [&](JsonValue const& release) {
            auto candidate = ParseOneRelease(release);
            if (!candidate) return;
            if (!best || candidate->version > best->version) best = std::move(candidate);
        };

        if (doc->type == JsonValue::Type::Array)
        {
            for (auto const& release : doc->arrayVal) consider(release);
        }
        else
        {
            consider(*doc);
        }

        if (best && best->version > currentVersion)
        {
            result.status = UpdateStatus::Available;
            result.release = std::move(*best);
        }
        else
        {
            result.status = UpdateStatus::UpToDate;
        }
        return result;
    }

    // ================================================================== SHA-256

    std::optional<std::string> ExtractExpectedSha256(std::string_view sumsContent, std::string_view targetFileName)
    {
        struct Entry { std::string hash; std::string name; };
        std::vector<Entry> entries;

        std::size_t start = 0;
        while (start <= sumsContent.size())
        {
            auto nl = sumsContent.find('\n', start);
            auto rawLine = sumsContent.substr(start, nl == std::string_view::npos ? std::string_view::npos : nl - start);
            start = (nl == std::string_view::npos) ? sumsContent.size() + 1 : nl + 1;

            auto line = Trim(rawLine);
            if (line.empty() || line.front() == '#') continue;

            auto split = line.find_first_of(" \t");
            if (split == std::string_view::npos) continue;

            auto hash = line.substr(0, split);
            if (!IsHex64(hash)) continue;

            auto remainder = Trim(line.substr(split));
            if (!remainder.empty() && remainder.front() == '*') remainder.remove_prefix(1);
            if (remainder.size() >= 2 && remainder[0] == '.' && (remainder[1] == '/' || remainder[1] == '\\'))
                remainder.remove_prefix(2);

            entries.push_back({ ToLowerAscii(hash), std::string(BaseName(remainder)) });
        }

        if (entries.empty()) return std::nullopt;

        if (!targetFileName.empty())
        {
            auto target = BaseName(targetFileName);
            for (auto const& e : entries)
            {
                if (EqualsNoCase(e.name, target)) return e.hash;
            }
            return std::nullopt;
        }
        if (entries.size() == 1) return entries[0].hash;
        return std::nullopt;
    }

    std::string Sha256Hex(std::string_view data)
    {
        Sha256 hasher;
        hasher.Update(data.data(), data.size());
        return hasher.FinalHex();
    }

#ifdef _WIN32
    namespace
    {
        std::optional<std::string> Sha256HexOfFileBCrypt(fs::path const& file)
        {
            std::ifstream in(file, std::ios::binary);
            if (!in) return std::nullopt;

            BCRYPT_ALG_HANDLE alg = nullptr;
            BCRYPT_HASH_HANDLE hash = nullptr;
            std::optional<std::string> result;

            if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return std::nullopt;
            if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0)
            {
                std::vector<char> buffer(64 * 1024);
                bool ok = true;
                while (in)
                {
                    in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                    auto got = in.gcount();
                    if (got > 0 && BCryptHashData(hash, reinterpret_cast<PUCHAR>(buffer.data()),
                        static_cast<ULONG>(got), 0) < 0)
                    {
                        ok = false;
                        break;
                    }
                }
                if (in.bad()) ok = false;

                std::array<UCHAR, 32> digest{};
                if (ok && BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) >= 0)
                {
                    static constexpr char kHex[] = "0123456789abcdef";
                    std::string hex;
                    for (auto byte : digest)
                    {
                        hex.push_back(kHex[byte >> 4]);
                        hex.push_back(kHex[byte & 0xF]);
                    }
                    result = std::move(hex);
                }
                BCryptDestroyHash(hash);
            }
            BCryptCloseAlgorithmProvider(alg, 0);
            return result;
        }
    }
#endif

    std::optional<std::string> Sha256HexOfFile(fs::path const& file)
    {
#ifdef _WIN32
        return Sha256HexOfFileBCrypt(file);
#else
        return Sha256HexOfFilePortable(file);
#endif
    }

    // ================================================================== 安装包校验

    bool LooksLikePeExecutable(fs::path const& file)
    {
        std::error_code ec;
        auto size = fs::file_size(file, ec);
        if (ec || size < 1024) return false;
        std::ifstream in(file, std::ios::binary);
        char magic[2]{};
        if (!in.read(magic, 2)) return false;
        return magic[0] == 'M' && magic[1] == 'Z';
    }

    VerifyResult VerifyInstallerFile(fs::path const& file, std::string_view expectedSha256Hex, std::uint64_t expectedSize)
    {
        VerifyResult r;
        r.expected = ToLowerAscii(expectedSha256Hex);

        std::error_code ec;
        if (!fs::is_regular_file(file, ec))
        {
            r.status = VerifyStatus::FileMissing;
            return r;
        }
        if (!LooksLikePeExecutable(file))
        {
            r.status = VerifyStatus::TooSmallOrNotPe;
            return r;
        }
        if (expectedSize > 0)
        {
            auto actualSize = fs::file_size(file, ec);
            if (ec || actualSize != expectedSize)
            {
                r.status = VerifyStatus::SizeMismatch;
                return r;
            }
        }
        auto hash = Sha256HexOfFile(file);
        if (!hash)
        {
            r.status = VerifyStatus::HashFailed;
            return r;
        }
        r.actual = *hash;
        r.status = (r.actual == r.expected) ? VerifyStatus::Ok : VerifyStatus::ChecksumMismatch;
        return r;
    }

    std::string LocalInstallerFileName(SemVer const& version)
    {
        return "MiDisplay-" + version.ToString() + "-Setup.exe";
    }

    std::wstring BuildSilentInstallArgs()
    {
        return std::wstring(kSilentInstallArgs.begin(), kSilentInstallArgs.end());
    }

    namespace
    {
        // 剥离路径末尾的 '\' 或 '/'（保留盘符根如 "C:\" -> "C:"），防止放在 "..." 末尾时触发 \" 转义把闭合引号吞掉
        std::wstring StripTrailingSlashes(std::wstring path)
        {
            while (path.size() > 1 && (path.back() == L'\\' || path.back() == L'/'))
            {
                path.pop_back();
            }
            return path;
        }

        bool EndsWithExeNoCase(std::wstring const& path)
        {
            if (path.size() < 4) return false;
            std::wstring tail = path.substr(path.size() - 4);
            for (auto& ch : tail)
            {
                if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
            }
            return tail == L".exe";
        }

        std::wstring NormalizeInstallDirArg(std::wstring const& dirOrExe)
        {
            if (dirOrExe.empty()) return {};
            std::wstring cleaned = StripTrailingSlashes(dirOrExe);
            if (EndsWithExeNoCase(cleaned))
            {
                auto sep = cleaned.find_last_of(L"\\/");
                if (sep == std::wstring::npos) return {};
                cleaned = StripTrailingSlashes(cleaned.substr(0, sep));
            }
            return cleaned;
        }
    }

    std::wstring BuildInstallerParameters(
        std::wstring const& targetInstallDir,
        std::wstring const& logFilePath)
    {
        std::wstring params = BuildSilentInstallArgs();
        std::wstring cleanDir = NormalizeInstallDirArg(targetInstallDir);
        if (!cleanDir.empty())
        {
            params += L" /DIR=\"" + cleanDir + L"\"";
        }
        std::wstring cleanLog = StripTrailingSlashes(logFilePath);
        if (!cleanLog.empty())
        {
            params += L" /LOG=\"" + cleanLog + L"\"";
        }
        return params;
    }

    std::wstring BuildUpgradeCommandLine(
        std::wstring const& installerPath,
        std::wstring const& targetInstallDirOrAppExe,
        std::wstring const& logFilePath)
    {
        std::wstring cmd = L"\"" + installerPath + L"\" ";
        cmd += BuildInstallerParameters(targetInstallDirOrAppExe, logFilePath);
        return cmd;
    }
}

// ====================================================================== Win32 执行层
#ifdef _WIN32
namespace MiDisplay::Updater
{
    namespace
    {
        constexpr DWORD kApiTimeoutMs = 8000;
        constexpr std::size_t kMaxApiBodyBytes = 8u * 1024u * 1024u;
        constexpr std::size_t kMaxChecksumBodyBytes = 1u * 1024u * 1024u;

        std::wstring Utf8ToWide(std::string const& text)
        {
            if (text.empty()) return {};
            int len = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
            if (len <= 0) return {};
            std::wstring out(static_cast<std::size_t>(len), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), len);
            return out;
        }

        std::string WideToUtf8(std::wstring const& text)
        {
            if (text.empty()) return {};
            int len = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
            if (len <= 0) return {};
            std::string out(static_cast<std::size_t>(len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), len, nullptr, nullptr);
            return out;
        }

        struct HInternet
        {
            HINTERNET handle{ nullptr };
            HInternet() = default;
            explicit HInternet(HINTERNET h) : handle(h) {}
            HInternet(HInternet const&) = delete;
            HInternet& operator=(HInternet const&) = delete;
            ~HInternet() { if (handle) WinHttpCloseHandle(handle); }
            explicit operator bool() const { return handle != nullptr; }
        };

        UpdateError MakeError(UpdateErrorCode code, std::string message, int httpStatus = 0)
        {
            UpdateError e;
            e.code = code;
            e.message = std::move(message);
            e.httpStatus = httpStatus;
            return e;
        }

        // 返回 false 表示中断（取消 / 超出上限）
        using ChunkSink = std::function<bool(char const* data, DWORD size, std::uint64_t contentLength)>;

        // 流式 HTTPS GET（WinHTTP 自动跟随 302，禁止 HTTPS -> HTTP 降级）
        UpdateError HttpGetStreaming(std::string const& url, std::wstring const& userAgent, bool githubApi,
            ChunkSink const& sink)
        {
            std::wstring wurl = Utf8ToWide(url);
            if (wurl.empty()) return MakeError(UpdateErrorCode::Network, "无效的下载地址");

            std::wstring host(256, L'\0');
            std::wstring path(4096, L'\0');
            URL_COMPONENTS parts{};
            parts.dwStructSize = sizeof(parts);
            parts.lpszHostName = host.data();
            parts.dwHostNameLength = static_cast<DWORD>(host.size());
            parts.lpszUrlPath = path.data();
            parts.dwUrlPathLength = static_cast<DWORD>(path.size());
            if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &parts))
                return MakeError(UpdateErrorCode::Network, "无法解析下载地址");
            if (parts.nScheme != INTERNET_SCHEME_HTTPS)
                return MakeError(UpdateErrorCode::Unsupported, "仅支持 HTTPS 下载地址");
            host.resize(parts.dwHostNameLength);
            path.resize(parts.dwUrlPathLength);
            if (path.empty()) path = L"/";

            HInternet session(WinHttpOpen(userAgent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
            if (!session) return MakeError(UpdateErrorCode::Network, "无法初始化 WinHTTP");
            WinHttpSetTimeouts(session.handle, static_cast<int>(kApiTimeoutMs), static_cast<int>(kApiTimeoutMs), 15000, 30000);

            HInternet connect(WinHttpConnect(session.handle, host.c_str(), parts.nPort, 0));
            if (!connect) return MakeError(UpdateErrorCode::Network, "无法连接 GitHub，请检查网络或代理设置");

            HInternet request(WinHttpOpenRequest(connect.handle, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
            if (!request) return MakeError(UpdateErrorCode::Network, "无法创建 HTTP 请求");

            DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
            WinHttpSetOption(request.handle, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

            std::wstring headers = githubApi
                ? L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n"
                : L"Accept: application/octet-stream\r\n";

            if (!WinHttpSendRequest(request.handle, headers.c_str(), static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
                !WinHttpReceiveResponse(request.handle, nullptr))
            {
                DWORD err = GetLastError();
                if (err == ERROR_WINHTTP_TIMEOUT)
                    return MakeError(UpdateErrorCode::Network, "连接 GitHub 超时，请检查网络后重试");
                return MakeError(UpdateErrorCode::Network, "无法连接 GitHub，请检查网络或代理设置（错误 " + std::to_string(err) + "）");
            }

            DWORD status = 0;
            DWORD statusSize = sizeof(status);
            WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX);
            if (status < 200 || status > 299)
            {
                std::string msg = (status == 403 || status == 429)
                    ? "GitHub API 访问受限（HTTP " + std::to_string(status) + "），请稍后再试"
                    : "GitHub 返回异常状态（HTTP " + std::to_string(status) + "）";
                return MakeError(UpdateErrorCode::HttpStatus, std::move(msg), static_cast<int>(status));
            }

            std::uint64_t contentLength = 0;
            {
                wchar_t lenBuf[32]{};
                DWORD lenSize = sizeof(lenBuf);
                if (WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                    lenBuf, &lenSize, WINHTTP_NO_HEADER_INDEX))
                {
                    contentLength = _wcstoui64(lenBuf, nullptr, 10);
                }
            }

            std::vector<char> buffer(64 * 1024);
            while (true)
            {
                DWORD available = 0;
                if (!WinHttpQueryDataAvailable(request.handle, &available))
                    return MakeError(UpdateErrorCode::Network, "下载中断：网络读取失败");
                if (available == 0) break;

                DWORD want = std::min<DWORD>(available, static_cast<DWORD>(buffer.size()));
                DWORD got = 0;
                if (!WinHttpReadData(request.handle, buffer.data(), want, &got))
                    return MakeError(UpdateErrorCode::Network, "下载中断：网络读取失败");
                if (got == 0) break;
                if (!sink(buffer.data(), got, contentLength))
                    return MakeError(UpdateErrorCode::Cancelled, "已取消");
            }
            return {};
        }

        std::wstring UserAgentFor(std::string const& version)
        {
            return L"MiDisplay-Windows/" + Utf8ToWide(version);
        }

        std::string DownloadToString(std::string const& url, std::wstring const& ua, bool githubApi,
            std::size_t maxBytes, UpdateError& error)
        {
            std::string body;
            error = HttpGetStreaming(url, ua, githubApi, [&](char const* data, DWORD size, std::uint64_t) {
                if (body.size() + size > maxBytes) return false;
                body.append(data, size);
                return true;
            });
            if (error.code == UpdateErrorCode::Cancelled)
                error = MakeError(UpdateErrorCode::Network, "响应体超出大小上限");
            return body;
        }
    }

    CheckOutcome CheckForUpdates(std::string const& currentVersion)
    {
        CheckOutcome outcome;
        auto current = ParseSemVer(currentVersion);
        if (!current)
        {
            outcome.error = MakeError(UpdateErrorCode::InvalidCurrentVersion, "当前版本号格式无效（" + currentVersion + "）");
            return outcome;
        }

        std::string url = "https://" + std::string(kReleasesEndpointHost) + std::string(kReleasesEndpointPath);
        UpdateError netError;
        std::string body = DownloadToString(url, UserAgentFor(current->ToString()), true, kMaxApiBodyBytes, netError);
        if (!netError.ok())
        {
            outcome.error = std::move(netError);
            return outcome;
        }

        outcome.result = ParseLatestReleaseJson(body, *current);
        if (outcome.result.status == UpdateStatus::InvalidJson)
            outcome.error = MakeError(UpdateErrorCode::InvalidJson, "无法解析 GitHub Releases 版本数据");
        return outcome;
    }

    DownloadOutcome DownloadAndVerifyUpdate(ReleaseAssetInfo const& info, std::atomic<bool>& cancelFlag,
        ProgressCallback onProgress)
    {
        DownloadOutcome outcome;
        std::error_code ec;

        if (info.installerUrl.empty())
        {
            outcome.error = MakeError(UpdateErrorCode::Network, "缺少安装包下载地址");
            return outcome;
        }
        // 强校验：没有 SHA256SUMS 一律拒绝执行下载到的安装包
        if (info.checksumUrl.empty())
        {
            outcome.error = MakeError(UpdateErrorCode::ChecksumMissing, "发布缺少 SHA256SUMS，已中止更新");
            return outcome;
        }

        fs::path dir = fs::temp_directory_path(ec) / "MiDisplay-Update";
        fs::create_directories(dir, ec);
        if (ec)
        {
            outcome.error = MakeError(UpdateErrorCode::Io, "无法创建临时下载目录");
            return outcome;
        }

        fs::path finalPath = dir / LocalInstallerFileName(info.version);
        fs::path partPath = finalPath;
        partPath += ".part";
        fs::remove(finalPath, ec);
        fs::remove(partPath, ec);

        std::wstring ua = UserAgentFor(info.version.ToString());

        // 1) 流式下载
        {
            std::ofstream out(partPath, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                outcome.error = MakeError(UpdateErrorCode::Io, "无法写入临时安装包");
                return outcome;
            }

            std::uint64_t downloaded = 0;
            int lastPercent = -2;
            auto lastTick = std::chrono::steady_clock::now();
            bool writeFailed = false;

            auto report = [&](std::uint64_t total, bool force) {
                if (!onProgress) return;
                if (total == 0) total = info.installerSize;
                int percent = total > 0 ? static_cast<int>(std::min<std::uint64_t>(100, downloaded * 100 / total)) : -1;
                auto now = std::chrono::steady_clock::now();
                if (!force && percent == lastPercent && now - lastTick < std::chrono::milliseconds(200)) return;
                lastPercent = percent;
                lastTick = now;
                onProgress(downloaded, total, percent);
            };

            std::uint64_t reportedTotal = 0;
            UpdateError err = HttpGetStreaming(info.installerUrl, ua, false,
                [&](char const* data, DWORD size, std::uint64_t contentLength) {
                    if (cancelFlag.load()) return false;
                    out.write(data, size);
                    if (!out) { writeFailed = true; return false; }
                    downloaded += size;
                    reportedTotal = contentLength;
                    report(contentLength, false);
                    return true;
                });
            out.close();

            if (writeFailed)
            {
                fs::remove(partPath, ec);
                outcome.error = MakeError(UpdateErrorCode::Io, "写入安装包失败（磁盘空间不足？）");
                return outcome;
            }
            if (cancelFlag.load() || err.code == UpdateErrorCode::Cancelled)
            {
                fs::remove(partPath, ec);
                outcome.error = MakeError(UpdateErrorCode::Cancelled, "已取消更新下载");
                return outcome;
            }
            if (!err.ok())
            {
                fs::remove(partPath, ec);
                outcome.error = std::move(err);
                return outcome;
            }
            report(reportedTotal, true);
        }

        // 2) 下载并解析 SHA256SUMS
        UpdateError sumsError;
        std::string sums = DownloadToString(info.checksumUrl, ua, false, kMaxChecksumBodyBytes, sumsError);
        if (!sumsError.ok())
        {
            fs::remove(partPath, ec);
            outcome.error = std::move(sumsError);
            return outcome;
        }
        auto expected = ExtractExpectedSha256(sums, info.installerName);
        if (!expected)
        {
            fs::remove(partPath, ec);
            outcome.error = MakeError(UpdateErrorCode::ChecksumMissing, "SHA256SUMS 中未找到安装包摘要，已中止更新");
            return outcome;
        }

        // 3) BCrypt SHA-256 + PE 魔数 + 大小校验
        auto verify = VerifyInstallerFile(partPath, *expected, info.installerSize);
        if (!verify.ok())
        {
            fs::remove(partPath, ec);
            switch (verify.status)
            {
            case VerifyStatus::ChecksumMismatch:
                outcome.error = MakeError(UpdateErrorCode::ChecksumMismatch, "更新包 SHA-256 校验不一致，已中止安装");
                break;
            case VerifyStatus::HashFailed:
                outcome.error = MakeError(UpdateErrorCode::Io, "无法计算安装包 SHA-256");
                break;
            default:
                outcome.error = MakeError(UpdateErrorCode::InvalidInstaller, "安装包损坏或不是有效的 Windows 可执行文件");
                break;
            }
            return outcome;
        }

        fs::rename(partPath, finalPath, ec);
        if (ec)
        {
            fs::remove(partPath, ec);
            outcome.error = MakeError(UpdateErrorCode::Io, "无法保存已校验的安装包");
            return outcome;
        }
        outcome.installerPath = finalPath;
        return outcome;
    }

    namespace
    {
        bool IsCurrentJobKillOnClose() noexcept
        {
            BOOL inJob = FALSE;
            if (!IsProcessInJob(GetCurrentProcess(), nullptr, &inJob) || !inJob)
            {
                return false;
            }
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
            if (!QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &info, sizeof(info), nullptr))
            {
                return false;
            }
            return (info.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) != 0;
        }

        // 当宿主位于禁止 breakaway 且带 KILL_ON_JOB_CLOSE 的父 Job（例如终端复用器 / 任务宿主）时，
        // 委托桌面 Shell (explorer.exe) 在独立会话进程树中启动 GUI 安装包，避免宿主退出时连带杀死安装包。
        bool TryLaunchViaDesktopExplorer(
            std::wstring const& exePath,
            std::wstring const& parameters,
            std::wstring const& workingDir) noexcept
        {
            HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            bool const shouldUninit = SUCCEEDED(hrInit);
            if (FAILED(hrInit) && hrInit != RPC_E_CHANGED_MODE)
            {
                return false;
            }

            // 使用 __uuidof 与内联 GUID 常量，避免 MinimalCoreWin=true 下依赖外部 uuid.lib 符号
            static constexpr GUID kSidSTopLevelBrowser =
                { 0x4C96BE40, 0x915C, 0x11CF, { 0x99, 0xD3, 0x00, 0xAA, 0x00, 0x4A, 0xE8, 0x37 } };

            bool launched = false;
            IShellWindows* shellWindows = nullptr;
            if (SUCCEEDED(CoCreateInstance(__uuidof(ShellWindows), nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&shellWindows))) && shellWindows)
            {
                VARIANT empty{};
                VariantInit(&empty);
                long hwndDesktop = 0;
                IDispatch* desktopDisp = nullptr;
                if (shellWindows->FindWindowSW(&empty, &empty, SWC_DESKTOP, &hwndDesktop, SWFO_NEEDDISPATCH, &desktopDisp) == S_OK && desktopDisp)
                {
                    IShellBrowser* browser = nullptr;
                    IServiceProvider* provider = nullptr;
                    if (SUCCEEDED(desktopDisp->QueryInterface(IID_PPV_ARGS(&provider))) && provider)
                    {
                        provider->QueryService(kSidSTopLevelBrowser, IID_PPV_ARGS(&browser));
                        provider->Release();
                    }
                    if (browser)
                    {
                        IShellView* shellView = nullptr;
                        if (SUCCEEDED(browser->QueryActiveShellView(&shellView)) && shellView)
                        {
                            IDispatch* folderViewDisp = nullptr;
                            if (SUCCEEDED(shellView->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&folderViewDisp))) && folderViewDisp)
                            {
                                IShellFolderViewDual* folderView = nullptr;
                                if (SUCCEEDED(folderViewDisp->QueryInterface(IID_PPV_ARGS(&folderView))) && folderView)
                                {
                                    IDispatch* appDisp = nullptr;
                                    if (SUCCEEDED(folderView->get_Application(&appDisp)) && appDisp)
                                    {
                                        IShellDispatch2* shellDisp = nullptr;
                                        if (SUCCEEDED(appDisp->QueryInterface(IID_PPV_ARGS(&shellDisp))) && shellDisp)
                                        {
                                            BSTR bFile = SysAllocString(exePath.c_str());
                                            VARIANT vArgs{};
                                            vArgs.vt = VT_BSTR;
                                            vArgs.bstrVal = SysAllocString(parameters.c_str());
                                            VARIANT vDir{};
                                            vDir.vt = VT_BSTR;
                                            vDir.bstrVal = SysAllocString(workingDir.c_str());
                                            VARIANT vOp{};
                                            vOp.vt = VT_BSTR;
                                            vOp.bstrVal = SysAllocString(L"open");
                                            VARIANT vShow{};
                                            vShow.vt = VT_I4;
                                            vShow.lVal = SW_SHOWNORMAL;

                                            if (bFile && vArgs.bstrVal && vDir.bstrVal && vOp.bstrVal)
                                            {
                                                launched = SUCCEEDED(shellDisp->ShellExecute(bFile, vArgs, vDir, vOp, vShow));
                                            }

                                            SysFreeString(bFile);
                                            VariantClear(&vArgs);
                                            VariantClear(&vDir);
                                            VariantClear(&vOp);
                                            shellDisp->Release();
                                        }
                                        appDisp->Release();
                                    }
                                    folderView->Release();
                                }
                                folderViewDisp->Release();
                            }
                            shellView->Release();
                        }
                        browser->Release();
                    }
                    desktopDisp->Release();
                }
                shellWindows->Release();
            }

            if (shouldUninit)
            {
                CoUninitialize();
            }
            return launched;
        }
    }

    UpdateError LaunchSilentUpgradeAndExit(fs::path const& verifiedInstallerPath, std::function<void()> onBeforeTerminate)
    {
        if (!LooksLikePeExecutable(verifiedInstallerPath))
        {
            AppLogger::Shared().Error("LaunchSilentUpgradeAndExit blocked: invalid installer PE file", LogCategory::Updater);
            return MakeError(UpdateErrorCode::InvalidInstaller, "安装包不存在或已损坏");
        }

        // 若当前运行目录含 Inno Setup 卸载器 unins000.exe，显式传 /DIR 原地覆盖该安装目录；
        // 便携目录运行时不传 /DIR，交由 Inno Setup 沿用历史注册表 InstallLocation 或默认 %LOCALAPPDATA%\Programs\MiDisplay。
        std::wstring targetInstallDir;
        {
            wchar_t selfBuf[MAX_PATH * 2]{};
            DWORD selfLen = GetModuleFileNameW(nullptr, selfBuf, static_cast<DWORD>(std::size(selfBuf)));
            if (selfLen > 0 && selfLen < std::size(selfBuf))
            {
                std::error_code ec;
                fs::path selfPath(std::wstring(selfBuf, selfLen));
                fs::path selfDir = selfPath.parent_path();
                if (!selfDir.empty() && fs::exists(selfDir / L"unins000.exe", ec))
                {
                    targetInstallDir = selfDir.wstring();
                }
            }
        }

        fs::path tempDirPath = verifiedInstallerPath.parent_path();
        std::wstring workDir = tempDirPath.empty() ? std::wstring{} : tempDirPath.wstring();
        std::wstring logFilePath = (tempDirPath / (verifiedInstallerPath.stem().wstring() + L"-install.log")).wstring();
        std::wstring installerW = verifiedInstallerPath.wstring();
        std::wstring params = BuildInstallerParameters(targetInstallDir, logFilePath);
        std::wstring cmd = BuildUpgradeCommandLine(installerW, targetInstallDir, logFilePath);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};

        std::vector<wchar_t> mutableCmd(cmd.begin(), cmd.end());
        mutableCmd.push_back(L'\0');

        // Setup.exe 本身即为 IMAGE_SUBSYSTEM_WINDOWS_GUI (PrivilegesRequired=lowest / asInvoker)：
        // 直接以原生 GUI 进程拉起，彻底根除 powershell.exe + DETACHED_PROCESS | CREATE_NO_WINDOW 控制台句柄冲突与杀软误拦；
        // 同时将工作目录显式切至 %TEMP%\MiDisplay-Update，杜绝子进程继承并锁住旧安装目录 {app}。
        DWORD const baseFlags = CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT;
        wchar_t const* cwdPtr = workDir.empty() ? nullptr : workDir.c_str();

        BOOL created = CreateProcessW(installerW.c_str(), mutableCmd.data(), nullptr, nullptr, FALSE,
            baseFlags | CREATE_BREAKAWAY_FROM_JOB, nullptr, cwdPtr, &si, &pi);
        char const* launchMethod = "CreateProcessW(breakaway)";

        if (!created && IsCurrentJobKillOnClose())
        {
            if (TryLaunchViaDesktopExplorer(installerW, params, workDir))
            {
                created = TRUE;
                launchMethod = "ExplorerShellDispatch(job-escape)";
            }
        }

        if (!created)
        {
            std::vector<wchar_t> retryCmd(cmd.begin(), cmd.end());
            retryCmd.push_back(L'\0');
            created = CreateProcessW(installerW.c_str(), retryCmd.data(), nullptr, nullptr, FALSE,
                baseFlags, nullptr, cwdPtr, &si, &pi);
            launchMethod = "CreateProcessW(direct)";
        }

        if (!created)
        {
            DWORD const err = GetLastError();
            AppLogger::Shared().Error("Failed to launch silent installer (" + std::to_string(err) + "): " + WideToUtf8(installerW),
                LogCategory::Updater);
            return MakeError(UpdateErrorCode::LaunchFailed,
                "无法启动自动覆盖安装程序（错误 " + std::to_string(err) + "）");
        }

        if (pi.hThread) CloseHandle(pi.hThread);
        if (pi.hProcess) CloseHandle(pi.hProcess);

        AppLogger::Shared().Info(std::string("Silent upgrade installer launched via ") + launchMethod +
            ", log=" + WideToUtf8(logFilePath), LogCategory::Updater);

        // 触发托盘与 UI 全链路优雅退出（还原软熄屏 Gamma 与背光；Setup.exe 内部将等待单实例互斥体释放并重启新版）
        if (onBeforeTerminate)
        {
            try { onBeforeTerminate(); }
            catch (...) {}
        }
        else
        {
            PostQuitMessage(0);
        }
        return {};
    }
}
#endif
