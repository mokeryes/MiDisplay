#pragma once

#include <cstdint>
#include <string>
#include <string_view>

// Shared validation for GPUI handles and the paired display-identify protocol.
namespace DisplayIdentify
{
    inline constexpr uint32_t kMaxTargets = 32;
    inline constexpr size_t kMaxPayload = 64u * 1024u;

    inline bool ValidText(std::string_view text, size_t maxBytes) noexcept
    {
        if (text.empty() || text.size() > maxBytes) return false;
        for (size_t i = 0; i < text.size();)
        {
            auto const first = static_cast<uint8_t>(text[i++]);
            if (first < 0x80u)
            {
                if (first < 0x20u || first == 0x7fu) return false;
                continue;
            }
            if (first < 0xc2u || first > 0xf4u) return false;
            unsigned const more = first < 0xe0u ? 1u : first < 0xf0u ? 2u : 3u;
            uint32_t scalar = first & (0x3fu >> more);
            for (unsigned j = 0; j < more; ++j)
            {
                if (i == text.size()) return false;
                auto const byte = static_cast<uint8_t>(text[i++]);
                if ((byte & 0xc0u) != 0x80u) return false;
                scalar = (scalar << 6u) | (byte & 0x3fu);
            }
            if (scalar <= 0x9fu || (more == 2 && scalar < 0x800u) || (more == 3 && scalar < 0x10000u)
                || (scalar >= 0xd800u && scalar <= 0xdfffu) || scalar > 0x10ffffu
                || scalar == 0x2028u || scalar == 0x2029u) return false;
        }
        return true;
    }

    struct Request
    {
        uint32_t monitor{};
        uint32_t screen{};
        uint32_t number{};
        std::string name;
        bool operator==(Request const&) const = default;
    };

    struct Target
    {
        std::string displayKey;
        uint32_t number{};
        std::string name;
        bool operator==(Target const&) const = default;
    };
}
