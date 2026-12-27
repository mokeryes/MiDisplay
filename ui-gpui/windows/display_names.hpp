#pragma once

#include "../../windows/DisplayIdentify.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace MiDisplay::GpuiIpc
{
inline constexpr size_t kDisplayNameMaxCodePoints = 16u;

// Both the Win32 prompt and the tray receive UTF-8. Count scalar values, not
// UTF-16 edit-control units, so supplementary characters fit on either path.
inline std::optional<std::string> NormalizeDisplayName(std::string_view text)
{
    constexpr std::string_view spaces = " \t\r\n";
    auto const first = text.find_first_not_of(spaces);
    if (first == text.npos) return std::nullopt;
    text = text.substr(first, text.find_last_not_of(spaces) - first + 1u);
    if (!DisplayIdentify::ValidText(text, kDisplayNameMaxCodePoints * 4u) || text.find_first_of("<>&\"'") != text.npos)
        return std::nullopt;
    size_t count = 0u;
    for (unsigned char ch : text)
    {
        if ((ch & 0xc0u) != 0x80u && ++count > kDisplayNameMaxCodePoints) return std::nullopt;
    }
    return std::string(text);
}

// Per-snapshot display labels. Never write labels back to physical identity,
// peer descriptors, or the geometry history maintained by ArrangementController.
class DisplayNameOverrides
{
public:
    explicit DisplayNameOverrides(std::string const& localHostId) : localPrefix_(localHostId + "|") {}

    void Add(std::string const& displayKey, std::string const& name)
    {
        if (!displayKey.empty() && !name.empty()) local_.try_emplace(FoldKey(displayKey), name);
    }

    std::string MonitorName(std::vector<std::string> const& endpoints, bool builtin, std::string const& canonical)
    {
        if (local_.empty()) return canonical;
        for (auto const& endpoint : endpoints)
        {
            if (!endpoint.starts_with(localPrefix_)) continue;
            auto const key = builtin ? "builtin" : FoldKey(endpoint.substr(localPrefix_.size()));
            auto it = local_.find(key);
            // Older TrayProtocol snapshots stored at most 95 ASCII key bytes.
            if (it == local_.end() && key.size() > 95u) it = local_.find(key.substr(0u, 95u));
            if (it == local_.end()) continue;
            auto const& name = it->second;
            // Preserve the topology's deterministic duplicate ordinal, if any.
            auto const suffix = std::string_view(canonical).substr((std::min)(canonical.size(), name.size()));
            bool const numbered = canonical.starts_with(name) && (suffix.size() == 4u || suffix.size() == 5u)
                && suffix.starts_with(" (") && suffix.back() == ')'
                && suffix[2] >= '1' && suffix[2] <= '9'
                && suffix.find_first_not_of("0123456789", 2u) == suffix.size() - 1u;
            auto const& label = numbered ? canonical : name;
            for (auto const& member : endpoints) labels_[member] = label;
            return label;
        }
        return canonical;
    }

    void ApplyToTile(std::string const& endpoint, std::string& name) const
    {
        if (auto it = labels_.find(endpoint); it != labels_.end()) name = it->second;
        else if (!local_.empty() && endpoint.starts_with(localPrefix_))
        {
            // A layout can arrive before its physical topology.
            auto const alias = local_.find(FoldKey(endpoint.substr(localPrefix_.size())));
            if (alias != local_.end()) name = alias->second;
        }
    }

private:
    static std::string FoldKey(std::string key)
    {
        for (auto& ch : key)
        {
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        }
        return key;
    }

    std::string localPrefix_;
    std::unordered_map<std::string, std::string> local_;
    std::unordered_map<std::string, std::string> labels_;
};
} // namespace MiDisplay::GpuiIpc
