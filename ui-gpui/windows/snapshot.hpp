#pragma once
#include "../../windows/TrayProtocol.h"
#include <cstddef>
#include <cstring>
#include <optional>

// Only read the fixed fields consumed by G1. Never retain WM_COPYDATA pointers.
inline std::optional<unsigned> brightness(ULONG_PTR id, const void *buffer, size_t bytes)
{
    using namespace TrayProtocol;
    if (!buffer || id != SnapshotId || bytes != sizeof(Snapshot))
        return {};
    auto field = [buffer](size_t offset) {
        int value;
        std::memcpy(&value, static_cast<const char *>(buffer) + offset, sizeof value);
        return value;
    };
    int count = field(offsetof(Snapshot, monitorCount));
    int value = field(offsetof(Snapshot, backlight));
    if (count < 0 || count > MaxMonitors || value < 0 || value > 100)
        return {};
    return static_cast<unsigned>(value);
}
