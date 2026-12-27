#include "SystemDisplay.h"
#include "AlphaDimmingOverlay.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <wingdi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace SystemDisplay
{
    namespace
    {
        struct CcdTargetMeta
        {
            std::wstring friendlyName;
            std::wstring monitorDevicePath;
            bool isBuiltin{ false };
            DisplayTransportFamily transportFamily{ DisplayTransportFamily::Unknown };
            int refreshRateHz{ 0 };
            int rotationDegrees{ 0 };
            int sourceWidth{ 0 };
            int sourceHeight{ 0 };
            uint64_t adapterLuid{ 0 };
            uint32_t vidpnTargetId{ 0 };
            bool hasVidpnTargetId{ false };
            uint32_t connectorInstance{ 0 };
            uint16_t edidManufactureId{ 0 };
            uint16_t edidProductCodeId{ 0 };
        };

        bool IsBuiltinOutputTechnology(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY tech) noexcept
        {
            switch (tech)
            {
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL:
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED:
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED:
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS:
                return true;
            default:
                return false;
            }
        }

        DisplayTransportFamily TransportFamilyFromCcd(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY tech) noexcept
        {
            switch (tech)
            {
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI:
                return DisplayTransportFamily::Hdmi;
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL:
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EXTERNAL:
                return DisplayTransportFamily::Dp;
            default:
                return DisplayTransportFamily::Unknown;
            }
        }

        bool SameLuid(LUID const& a, LUID const& b) noexcept
        {
            return a.HighPart == b.HighPart && a.LowPart == b.LowPart;
        }

        std::wstring NormalizeDevicePathKey(std::wstring_view raw)
        {
            auto trimmed = Detail::TrimWide(raw);
            std::wstring out;
            out.reserve(trimmed.size());
            for (wchar_t ch : trimmed)
            {
                out.push_back(Detail::ToAsciiUpper(ch));
            }
            return out;
        }

        std::optional<UINT32> GetPathSourceModeIdx(DISPLAYCONFIG_PATH_INFO const& path, size_t modeCount) noexcept
        {
#ifdef DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE
            if ((path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE) != 0)
            {
                UINT32 idx = path.sourceInfo.sourceModeInfoIdx;
                return (idx != 0xFFFFu && idx < modeCount) ? std::optional<UINT32>(idx) : std::nullopt;
            }
#endif
            UINT32 idx = path.sourceInfo.modeInfoIdx;
            return (idx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && idx < modeCount)
                ? std::optional<UINT32>(idx)
                : std::nullopt;
        }

        std::optional<UINT32> GetPathTargetModeIdx(DISPLAYCONFIG_PATH_INFO const& path, size_t modeCount) noexcept
        {
#ifdef DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE
            if ((path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE) != 0)
            {
                UINT32 idx = path.targetInfo.targetModeInfoIdx;
                return (idx != 0xFFFFu && idx < modeCount) ? std::optional<UINT32>(idx) : std::nullopt;
            }
#endif
            UINT32 idx = path.targetInfo.modeInfoIdx;
            return (idx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && idx < modeCount)
                ? std::optional<UINT32>(idx)
                : std::nullopt;
        }

        std::optional<UINT32> GetPathDesktopModeIdx(DISPLAYCONFIG_PATH_INFO const& path, size_t modeCount) noexcept
        {
#ifdef DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE
            if ((path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE) != 0)
            {
                UINT32 idx = path.targetInfo.desktopModeInfoIdx;
                return (idx != 0xFFFFu && idx < modeCount) ? std::optional<UINT32>(idx) : std::nullopt;
            }
#else
            (void)path;
            (void)modeCount;
#endif
            return std::nullopt;
        }

        void SetPathSourceModeIdx(DISPLAYCONFIG_PATH_INFO& path, std::optional<UINT32> idx) noexcept
        {
#ifdef DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE
            if ((path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE) != 0)
            {
                if (idx.has_value())
                {
                    path.sourceInfo.sourceModeInfoIdx = (*idx & 0xFFFFu);
                }
                else
                {
                    path.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
                }
                return;
            }
#endif
            path.sourceInfo.modeInfoIdx = idx.value_or(DISPLAYCONFIG_PATH_MODE_IDX_INVALID);
        }

        void SetPathTargetModeIdx(
            DISPLAYCONFIG_PATH_INFO& path,
            std::optional<UINT32> tgtIdx,
            std::optional<UINT32> deskIdx) noexcept
        {
#ifdef DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE
            if ((path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE) != 0)
            {
                path.targetInfo.targetModeInfoIdx = tgtIdx.has_value() ? (*tgtIdx & 0xFFFFu) : 0xFFFFu;
                path.targetInfo.desktopModeInfoIdx = deskIdx.has_value() ? (*deskIdx & 0xFFFFu) : 0xFFFFu;
                return;
            }
#else
            (void)deskIdx;
#endif
            path.targetInfo.modeInfoIdx = tgtIdx.value_or(DISPLAYCONFIG_PATH_MODE_IDX_INVALID);
        }

        bool QueryCcdPathsAndModes(
            UINT32 queryFlags,
            std::vector<DISPLAYCONFIG_PATH_INFO>& outPaths,
            std::vector<DISPLAYCONFIG_MODE_INFO>& outModes,
            int32_t* outLastStatus = nullptr)
        {
            outPaths.clear();
            outModes.clear();
            if (outLastStatus) *outLastStatus = static_cast<int32_t>(ERROR_SUCCESS);

            LONG status = ERROR_SUCCESS;
            for (int attempt = 0; attempt < 4; ++attempt)
            {
                UINT32 pathCount = 0;
                UINT32 modeCount = 0;
                status = ::GetDisplayConfigBufferSizes(queryFlags, &pathCount, &modeCount);
                if (status != ERROR_SUCCESS)
                {
                    if (outLastStatus) *outLastStatus = static_cast<int32_t>(status);
                    outPaths.clear();
                    outModes.clear();
                    return false;
                }
                if (pathCount == 0)
                {
                    if (outLastStatus) *outLastStatus = static_cast<int32_t>(ERROR_SUCCESS);
                    outPaths.clear();
                    outModes.clear();
                    return false;
                }
                outPaths.resize(pathCount);
                outModes.resize(modeCount);
                DISPLAYCONFIG_TOPOLOGY_ID topologyId{};
                DISPLAYCONFIG_TOPOLOGY_ID* topologyIdPtr =
                    ((queryFlags & QDC_DATABASE_CURRENT) == QDC_DATABASE_CURRENT) ? &topologyId : nullptr;
                status = ::QueryDisplayConfig(
                    queryFlags,
                    &pathCount,
                    outPaths.data(),
                    &modeCount,
                    outModes.empty() ? nullptr : outModes.data(),
                    topologyIdPtr);
                if (status == ERROR_SUCCESS)
                {
                    outPaths.resize(pathCount);
                    outModes.resize(modeCount);
                    if (outLastStatus) *outLastStatus = static_cast<int32_t>(ERROR_SUCCESS);
                    return !outPaths.empty();
                }
                if (status != ERROR_INSUFFICIENT_BUFFER)
                {
                    if (outLastStatus) *outLastStatus = static_cast<int32_t>(status);
                    outPaths.clear();
                    outModes.clear();
                    return false;
                }
            }
            if (outLastStatus) *outLastStatus = static_cast<int32_t>(status);
            outPaths.clear();
            outModes.clear();
            return false;
        }

        std::wstring ResolvePathMonitorKey(DISPLAYCONFIG_PATH_INFO const& path)
        {
            DISPLAYCONFIG_TARGET_DEVICE_NAME targetName{};
            targetName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
            targetName.header.size = sizeof(targetName);
            targetName.header.adapterId = path.targetInfo.adapterId;
            targetName.header.id = path.targetInfo.id;
            if (::DisplayConfigGetDeviceInfo(&targetName.header) == ERROR_SUCCESS
                && targetName.monitorDevicePath[0] != L'\0')
            {
                return std::wstring(targetName.monitorDevicePath);
            }

            if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0)
            {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName{};
                sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                sourceName.header.size = sizeof(sourceName);
                sourceName.header.adapterId = path.sourceInfo.adapterId;
                sourceName.header.id = path.sourceInfo.id;
                if (::DisplayConfigGetDeviceInfo(&sourceName.header) == ERROR_SUCCESS
                    && sourceName.viewGdiDeviceName[0] != L'\0')
                {
                    return std::wstring(sourceName.viewGdiDeviceName);
                }
            }
            return {};
        }

        // 严禁包含 SDC_SAVE_TO_DATABASE：确保会话软断开完全临时化，不污染 Windows 持久多屏拓扑数据库
        bool ApplySuppliedDisplayConfig(
            std::vector<DISPLAYCONFIG_PATH_INFO> const& paths,
            std::vector<DISPLAYCONFIG_MODE_INFO> const& modes,
            bool tryExactFirst = true,
            int32_t* outLastStatus = nullptr)
        {
            if (paths.empty())
            {
                if (outLastStatus) *outLastStatus = static_cast<int32_t>(ERROR_INVALID_PARAMETER);
                return false;
            }

            if (tryExactFirst)
            {
                auto pathsCopy = paths;
                auto modesCopy = modes;
                LONG exactStatus = ::SetDisplayConfig(
                    static_cast<UINT32>(pathsCopy.size()),
                    pathsCopy.data(),
                    static_cast<UINT32>(modesCopy.size()),
                    modesCopy.empty() ? nullptr : modesCopy.data(),
                    SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG);
                if (outLastStatus) *outLastStatus = static_cast<int32_t>(exactStatus);
                if (exactStatus == ERROR_SUCCESS)
                {
                    return true;
                }
            }

            auto pathsCopy = paths;
            auto modesCopy = modes;
            LONG flexStatus = ::SetDisplayConfig(
                static_cast<UINT32>(pathsCopy.size()),
                pathsCopy.data(),
                static_cast<UINT32>(modesCopy.size()),
                modesCopy.empty() ? nullptr : modesCopy.data(),
                SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
            if (outLastStatus) *outLastStatus = static_cast<int32_t>(flexStatus);
            return flexStatus == ERROR_SUCCESS;
        }

        size_t CountActivePaths(std::vector<DISPLAYCONFIG_PATH_INFO> const& paths) noexcept
        {
            size_t count = 0;
            for (auto const& path : paths)
            {
                if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0)
                {
                    ++count;
                }
            }
            return count;
        }

        size_t QueryActivePathCountUnlocked()
        {
            std::vector<DISPLAYCONFIG_PATH_INFO> activePaths;
            std::vector<DISPLAYCONFIG_MODE_INFO> activeModes;
            if (!QueryCcdPathsAndModes(QDC_ONLY_ACTIVE_PATHS, activePaths, activeModes))
            {
                return 0;
            }
            return CountActivePaths(activePaths);
        }

        // 确保活跃路径中始终存在 (0, 0) 主屏原点（若原主屏被临时软断开，将剩余屏幕整体平移至以首块剩余屏为 (0, 0)）
        void EnsurePrimaryZeroOrigin(
            std::vector<DISPLAYCONFIG_PATH_INFO> const& activePaths,
            std::vector<DISPLAYCONFIG_MODE_INFO>& modes) noexcept
        {
            std::vector<UINT32> activeSourceModeIndices;
            activeSourceModeIndices.reserve(activePaths.size());
            bool hasZeroOrigin = false;

            for (auto const& path : activePaths)
            {
                if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;
                auto srcIdx = GetPathSourceModeIdx(path, modes.size());
                if (!srcIdx.has_value()) continue;
                auto const& mode = modes[*srcIdx];
                if (mode.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) continue;

                if (std::find(activeSourceModeIndices.begin(), activeSourceModeIndices.end(), *srcIdx)
                    == activeSourceModeIndices.end())
                {
                    activeSourceModeIndices.push_back(*srcIdx);
                }
                if (mode.sourceMode.position.x == 0 && mode.sourceMode.position.y == 0)
                {
                    hasZeroOrigin = true;
                }
            }

            if (hasZeroOrigin || activeSourceModeIndices.empty())
            {
                return;
            }

            LONG const ox = modes[activeSourceModeIndices.front()].sourceMode.position.x;
            LONG const oy = modes[activeSourceModeIndices.front()].sourceMode.position.y;
            for (UINT32 idx : activeSourceModeIndices)
            {
                modes[idx].sourceMode.position.x -= ox;
                modes[idx].sourceMode.position.y -= oy;
            }
        }

        bool BuildFilteredActiveConfig(
            std::vector<DISPLAYCONFIG_PATH_INFO> const& srcPaths,
            std::vector<DISPLAYCONFIG_MODE_INFO> const& srcModes,
            std::unordered_set<std::wstring> const& excludedNormKeys,
            std::vector<DISPLAYCONFIG_PATH_INFO>& outPaths,
            std::vector<DISPLAYCONFIG_MODE_INFO>& outModes,
            size_t* outRemainingUniqueMonitors = nullptr)
        {
            outPaths.clear();
            outModes.clear();

            std::unordered_set<std::wstring> remainingMonitors;
            std::unordered_map<UINT32, UINT32> remappedModes;

            auto remapMode = [&](std::optional<UINT32> oldIdx) -> std::optional<UINT32> {
                if (!oldIdx.has_value() || *oldIdx >= srcModes.size()) return std::nullopt;
                auto it = remappedModes.find(*oldIdx);
                if (it != remappedModes.end()) return it->second;
                UINT32 newIdx = static_cast<UINT32>(outModes.size());
                outModes.push_back(srcModes[*oldIdx]);
                remappedModes.emplace(*oldIdx, newIdx);
                return newIdx;
            };

            for (auto const& path : srcPaths)
            {
                if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;
                std::wstring normKey = NormalizeDevicePathKey(ResolvePathMonitorKey(path));
                if (!normKey.empty() && excludedNormKeys.contains(normKey))
                {
                    continue;
                }

                if (!normKey.empty())
                {
                    remainingMonitors.insert(normKey);
                }

                DISPLAYCONFIG_PATH_INFO copy = path;
                auto newSrcIdx = remapMode(GetPathSourceModeIdx(path, srcModes.size()));
                auto newTgtIdx = remapMode(GetPathTargetModeIdx(path, srcModes.size()));
                auto newDeskIdx = remapMode(GetPathDesktopModeIdx(path, srcModes.size()));
                SetPathSourceModeIdx(copy, newSrcIdx);
                SetPathTargetModeIdx(copy, newTgtIdx, newDeskIdx);
                outPaths.push_back(copy);
            }

            if (outRemainingUniqueMonitors)
            {
                *outRemainingUniqueMonitors = remainingMonitors.size();
            }
            if (remainingMonitors.empty() || outPaths.empty())
            {
                outPaths.clear();
                outModes.clear();
                return false;
            }

            EnsurePrimaryZeroOrigin(outPaths, outModes);
            return true;
        }

        struct SavedTargetTopology
        {
            std::wstring originalStableKey;
            DISPLAYCONFIG_PATH_INFO savedPath{};
            bool hasSourceMode{ false };
            DISPLAYCONFIG_MODE_INFO sourceMode{};
            bool hasTargetMode{ false };
            DISPLAYCONFIG_MODE_INFO targetMode{};
            bool hasDesktopMode{ false };
            DISPLAYCONFIG_MODE_INFO desktopMode{};
        };

        std::mutex g_ccdMutex;
        std::atomic<bool> g_hasSoftDisconnectedDisplays{ false };
        std::vector<DISPLAYCONFIG_PATH_INFO> g_baselineActivePaths;
        std::vector<DISPLAYCONFIG_MODE_INFO> g_baselineActiveModes;
        std::unordered_map<std::wstring, SavedTargetTopology> g_disconnectedTargets;

        TargetAvailabilityProbe ProbeTargetAvailabilityUnlocked(std::wstring const& normTargetKey)
        {
            if (normTargetKey.empty())
            {
                return TargetAvailabilityProbe{
                    TargetAvailabilityState::Unavailable,
                    static_cast<int32_t>(ERROR_INVALID_PARAMETER)
                };
            }

            std::vector<DISPLAYCONFIG_PATH_INFO> allPaths;
            std::vector<DISPLAYCONFIG_MODE_INFO> allModes;
            int32_t status = static_cast<int32_t>(ERROR_SUCCESS);
            if (!QueryCcdPathsAndModes(QDC_ALL_PATHS, allPaths, allModes, &status))
            {
                return TargetAvailabilityProbe{
                    TargetAvailabilityState::QueryFailed,
                    status
                };
            }

            for (auto const& path : allPaths)
            {
                if (path.targetInfo.targetAvailable == FALSE) continue;
                std::wstring pathKey = NormalizeDevicePathKey(ResolvePathMonitorKey(path));
                if (!pathKey.empty() && pathKey == normTargetKey)
                {
                    return TargetAvailabilityProbe{
                        TargetAvailabilityState::Available,
                        static_cast<int32_t>(ERROR_SUCCESS)
                    };
                }
            }

            return TargetAvailabilityProbe{
                TargetAvailabilityState::Unavailable,
                static_cast<int32_t>(ERROR_SUCCESS)
            };
        }

        bool IsTargetCurrentlyActiveUnlocked(
            std::wstring const& normTargetKey,
            size_t* outActivePathCount = nullptr,
            int32_t* outQueryStatus = nullptr)
        {
            if (outActivePathCount) *outActivePathCount = 0;
            if (outQueryStatus) *outQueryStatus = static_cast<int32_t>(ERROR_SUCCESS);
            if (normTargetKey.empty())
            {
                if (outQueryStatus) *outQueryStatus = static_cast<int32_t>(ERROR_INVALID_PARAMETER);
                return false;
            }

            std::vector<DISPLAYCONFIG_PATH_INFO> activePaths;
            std::vector<DISPLAYCONFIG_MODE_INFO> activeModes;
            int32_t status = static_cast<int32_t>(ERROR_SUCCESS);
            if (!QueryCcdPathsAndModes(QDC_ONLY_ACTIVE_PATHS, activePaths, activeModes, &status))
            {
                if (outQueryStatus) *outQueryStatus = status;
                return false;
            }

            size_t activeCount = 0;
            bool found = false;
            for (auto const& path : activePaths)
            {
                if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;
                ++activeCount;
                if (!found)
                {
                    std::wstring pathKey = NormalizeDevicePathKey(ResolvePathMonitorKey(path));
                    if (!pathKey.empty() && pathKey == normTargetKey)
                    {
                        found = true;
                    }
                }
            }
            if (outActivePathCount) *outActivePathCount = activeCount;
            if (outQueryStatus) *outQueryStatus = static_cast<int32_t>(ERROR_SUCCESS);
            return found;
        }

        // 调用方须持有 g_ccdMutex；全程严禁 SDC_SAVE_TO_DATABASE，保留全部当前活跃屏并定向激活目标非活动物理屏
        bool ActivateDetachedTargetUnlocked(
            std::wstring const& normTargetKey,
            std::string& outBranch,
            int32_t& outLastStatus,
            int32_t& outQueryStatus)
        {
            outBranch = "activate_query_failed";
            outLastStatus = static_cast<int32_t>(ERROR_SUCCESS);
            outQueryStatus = static_cast<int32_t>(ERROR_SUCCESS);

            std::vector<DISPLAYCONFIG_PATH_INFO> curActivePaths;
            std::vector<DISPLAYCONFIG_MODE_INFO> curActiveModes;
            int32_t qStatus = static_cast<int32_t>(ERROR_SUCCESS);
            if (!QueryCcdPathsAndModes(QDC_ONLY_ACTIVE_PATHS, curActivePaths, curActiveModes, &qStatus))
            {
                outQueryStatus = qStatus;
                outLastStatus = qStatus;
                return false;
            }

            std::vector<DISPLAYCONFIG_PATH_INFO> allPaths;
            std::vector<DISPLAYCONFIG_MODE_INFO> allModes;
            if (!QueryCcdPathsAndModes(QDC_ALL_PATHS, allPaths, allModes, &qStatus))
            {
                outQueryStatus = qStatus;
                outLastStatus = qStatus;
                return false;
            }

            auto isSourceUsed = [&](LUID const& adapterId, UINT32 sourceId) -> bool {
                for (auto const& ap : curActivePaths)
                {
                    if ((ap.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;
                    if (SameLuid(ap.sourceInfo.adapterId, adapterId) && ap.sourceInfo.id == sourceId)
                    {
                        return true;
                    }
                }
                return false;
            };

            std::unordered_set<std::wstring> curActiveKeys;
            curActiveKeys.reserve(curActivePaths.size());
            bool hasZeroOrigin = false;
            LONG maxActiveRight = 0;
            for (auto const& ap : curActivePaths)
            {
                if ((ap.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;
                std::wstring key = NormalizeDevicePathKey(ResolvePathMonitorKey(ap));
                if (!key.empty())
                {
                    curActiveKeys.insert(std::move(key));
                }
                if (auto sIdx = GetPathSourceModeIdx(ap, curActiveModes.size()))
                {
                    auto const& sm = curActiveModes[*sIdx];
                    if (sm.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
                    {
                        if (sm.sourceMode.position.x == 0 && sm.sourceMode.position.y == 0)
                        {
                            hasZeroOrigin = true;
                        }
                        LONG rightEdge = sm.sourceMode.position.x + static_cast<LONG>(sm.sourceMode.width);
                        maxActiveRight = std::max(maxActiveRight, rightEdge);
                    }
                }
            }

            std::vector<DISPLAYCONFIG_PATH_INFO> dbPaths;
            std::vector<DISPLAYCONFIG_MODE_INFO> dbModes;
            bool const hasDb = QueryCcdPathsAndModes(QDC_DATABASE_CURRENT, dbPaths, dbModes);

            // 分支 1：db_targeted_merge — 从系统 CCD 持久数据库合并目标屏完整模式（不写库、不丢失当前活跃屏）
            if (hasDb)
            {
                DISPLAYCONFIG_PATH_INFO const* matchedDbPath = nullptr;
                for (auto const& p : dbPaths)
                {
                    if ((p.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;
                    if (NormalizeDevicePathKey(ResolvePathMonitorKey(p)) == normTargetKey)
                    {
                        matchedDbPath = &p;
                        break;
                    }
                }

                if (matchedDbPath != nullptr)
                {
                    DISPLAYCONFIG_PATH_INFO mergedPath = *matchedDbPath;
                    mergedPath.flags |= DISPLAYCONFIG_PATH_ACTIVE;
                    bool sourceReady = !isSourceUsed(mergedPath.sourceInfo.adapterId, mergedPath.sourceInfo.id);

                    if (!sourceReady)
                    {
                        for (auto const& candidate : allPaths)
                        {
                            if ((candidate.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0) continue;
                            if (candidate.targetInfo.targetAvailable == FALSE) continue;
                            if (!SameLuid(candidate.sourceInfo.adapterId, mergedPath.sourceInfo.adapterId)) continue;
                            if (NormalizeDevicePathKey(ResolvePathMonitorKey(candidate)) != normTargetKey) continue;
                            if (isSourceUsed(candidate.sourceInfo.adapterId, candidate.sourceInfo.id)) continue;

                            mergedPath.sourceInfo.id = candidate.sourceInfo.id;
                            sourceReady = true;
                            break;
                        }
                    }

                    if (sourceReady)
                    {
                        outBranch = "db_targeted_merge";
                        auto nextPaths = curActivePaths;
                        auto nextModes = curActiveModes;

                        std::optional<UINT32> newSrcIdx;
                        if (auto dbSrcIdx = GetPathSourceModeIdx(*matchedDbPath, dbModes.size()))
                        {
                            DISPLAYCONFIG_MODE_INFO sm = dbModes[*dbSrcIdx];
                            sm.id = mergedPath.sourceInfo.id;
                            sm.adapterId = mergedPath.sourceInfo.adapterId;
                            if (sm.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE
                                && hasZeroOrigin
                                && sm.sourceMode.position.x == 0
                                && sm.sourceMode.position.y == 0)
                            {
                                sm.sourceMode.position.x = (maxActiveRight > 0) ? maxActiveRight : 1920;
                            }
                            newSrcIdx = static_cast<UINT32>(nextModes.size());
                            nextModes.push_back(sm);
                        }

                        std::optional<UINT32> newTgtIdx;
                        if (auto dbTgtIdx = GetPathTargetModeIdx(*matchedDbPath, dbModes.size()))
                        {
                            DISPLAYCONFIG_MODE_INFO tm = dbModes[*dbTgtIdx];
                            tm.id = mergedPath.targetInfo.id;
                            tm.adapterId = mergedPath.targetInfo.adapterId;
                            newTgtIdx = static_cast<UINT32>(nextModes.size());
                            nextModes.push_back(tm);
                        }

                        std::optional<UINT32> newDeskIdx;
                        if (auto dbDeskIdx = GetPathDesktopModeIdx(*matchedDbPath, dbModes.size()))
                        {
                            DISPLAYCONFIG_MODE_INFO dm = dbModes[*dbDeskIdx];
                            dm.id = mergedPath.targetInfo.id;
                            dm.adapterId = mergedPath.targetInfo.adapterId;
                            newDeskIdx = static_cast<UINT32>(nextModes.size());
                            nextModes.push_back(dm);
                        }

                        SetPathSourceModeIdx(mergedPath, newSrcIdx);
                        SetPathTargetModeIdx(mergedPath, newTgtIdx, newDeskIdx);
                        nextPaths.push_back(mergedPath);

                        int32_t applyStatus = static_cast<int32_t>(ERROR_SUCCESS);
                        if (ApplySuppliedDisplayConfig(nextPaths, nextModes, /*tryExactFirst=*/false, &applyStatus))
                        {
                            outLastStatus = applyStatus;
                            int32_t verifyStatus = static_cast<int32_t>(ERROR_SUCCESS);
                            if (IsTargetCurrentlyActiveUnlocked(normTargetKey, nullptr, &verifyStatus))
                            {
                                outQueryStatus = verifyStatus;
                                return true;
                            }
                            outQueryStatus = verifyStatus;
                        }
                        else
                        {
                            outLastStatus = applyStatus;
                        }
                    }
                }
            }

            // 分支 2：all_paths_auto — 从 QDC_ALL_PATHS 选择空闲 sourceId 的可用路径交由 CCD 自动求解模式
            DISPLAYCONFIG_PATH_INFO const* autoCandidate = nullptr;
            for (auto const& candidate : allPaths)
            {
                if ((candidate.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0) continue;
                if (candidate.targetInfo.targetAvailable == FALSE) continue;
                if (NormalizeDevicePathKey(ResolvePathMonitorKey(candidate)) != normTargetKey) continue;
                if (isSourceUsed(candidate.sourceInfo.adapterId, candidate.sourceInfo.id)) continue;
                autoCandidate = &candidate;
                break;
            }

            if (autoCandidate != nullptr)
            {
                outBranch = "all_paths_auto";
                auto nextPaths = curActivePaths;
                auto nextModes = curActiveModes;
                DISPLAYCONFIG_PATH_INFO autoPath = *autoCandidate;
                autoPath.flags |= DISPLAYCONFIG_PATH_ACTIVE;
                SetPathSourceModeIdx(autoPath, std::nullopt);
                SetPathTargetModeIdx(autoPath, std::nullopt, std::nullopt);
                nextPaths.push_back(autoPath);

                int32_t applyStatus = static_cast<int32_t>(ERROR_SUCCESS);
                if (ApplySuppliedDisplayConfig(nextPaths, nextModes, /*tryExactFirst=*/false, &applyStatus))
                {
                    outLastStatus = applyStatus;
                    int32_t verifyStatus = static_cast<int32_t>(ERROR_SUCCESS);
                    if (IsTargetCurrentlyActiveUnlocked(normTargetKey, nullptr, &verifyStatus))
                    {
                        outQueryStatus = verifyStatus;
                        return true;
                    }
                    outQueryStatus = verifyStatus;
                }
                else
                {
                    outLastStatus = applyStatus;
                }
            }

            // 分支 3：db_current_exact_set — 仅当无其他软断开屏且 DB 活跃键集精确等于 curActiveKeys ∪ {normTargetKey}
            if (hasDb && g_disconnectedTargets.empty())
            {
                std::unordered_set<std::wstring> dbActiveKeys;
                bool dbKeysComplete = true;
                for (auto const& p : dbPaths)
                {
                    if ((p.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;
                    std::wstring key = NormalizeDevicePathKey(ResolvePathMonitorKey(p));
                    if (key.empty())
                    {
                        dbKeysComplete = false;
                        break;
                    }
                    dbActiveKeys.insert(std::move(key));
                }

                std::unordered_set<std::wstring> expectedKeys = curActiveKeys;
                expectedKeys.insert(normTargetKey);

                if (dbKeysComplete && !dbActiveKeys.empty() && dbActiveKeys == expectedKeys)
                {
                    outBranch = "db_current_exact_set";
                    LONG dbStatus = ::SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_USE_DATABASE_CURRENT);
                    outLastStatus = static_cast<int32_t>(dbStatus);
                    if (dbStatus == ERROR_SUCCESS)
                    {
                        int32_t verifyStatus = static_cast<int32_t>(ERROR_SUCCESS);
                        if (IsTargetCurrentlyActiveUnlocked(normTargetKey, nullptr, &verifyStatus))
                        {
                            outQueryStatus = verifyStatus;
                            return true;
                        }
                        outQueryStatus = verifyStatus;
                    }
                }
            }

            if (outBranch == "activate_query_failed")
            {
                outBranch = "no_available_candidate";
                outLastStatus = static_cast<int32_t>(ERROR_NOT_FOUND);
            }
            return false;
        }

        // 调用方须持有 g_ccdMutex；每次 SetDisplayConfig 成功后强制后验 IsTargetCurrentlyActiveUnlocked
        bool SoftReconnectUnlocked(
            std::wstring const& normTargetKey,
            std::chrono::steady_clock::time_point startTime,
            CcdOperationDiagnostics* outDiag)
        {
            auto finalizeDiag = [&](
                std::string const& branch,
                int32_t lastStatus,
                size_t beforeCount,
                bool targetActiveAfter,
                int32_t queryStatus = static_cast<int32_t>(ERROR_SUCCESS),
                std::optional<size_t> afterCount = std::nullopt) {
                if (!outDiag) return;
                auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - startTime).count();
                outDiag->elapsedMs = (elapsed > 0) ? static_cast<uint64_t>(elapsed) : 0ULL;
                outDiag->branch = branch;
                outDiag->lastStatus = lastStatus;
                outDiag->activePathsBefore = beforeCount;
                outDiag->activePathsAfter = afterCount.has_value() ? *afterCount : QueryActivePathCountUnlocked();
                outDiag->targetActiveAfter = targetActiveAfter;
                outDiag->queryStatus = queryStatus;
            };

            auto it = g_disconnectedTargets.find(normTargetKey);
            if (it == g_disconnectedTargets.end())
            {
                size_t activeBefore = 0;
                if (IsTargetCurrentlyActiveUnlocked(normTargetKey, &activeBefore))
                {
                    finalizeDiag("already_active", static_cast<int32_t>(ERROR_SUCCESS), activeBefore, true, static_cast<int32_t>(ERROR_SUCCESS), activeBefore);
                    return true;
                }

                auto const probe = ProbeTargetAvailabilityUnlocked(normTargetKey);
                if (probe.state == TargetAvailabilityState::QueryFailed)
                {
                    finalizeDiag("query_failed", probe.lastStatus, activeBefore, false, probe.lastStatus, activeBefore);
                    return false;
                }
                if (probe.state == TargetAvailabilityState::Unavailable)
                {
                    finalizeDiag("hpd_unavailable", static_cast<int32_t>(ERROR_DEVICE_NOT_CONNECTED), activeBefore, false, probe.lastStatus, activeBefore);
                    return false;
                }

                std::string actBranch;
                int32_t actLastStatus = static_cast<int32_t>(ERROR_SUCCESS);
                int32_t actQueryStatus = static_cast<int32_t>(ERROR_SUCCESS);
                if (ActivateDetachedTargetUnlocked(normTargetKey, actBranch, actLastStatus, actQueryStatus))
                {
                    finalizeDiag(actBranch, actLastStatus, activeBefore, true, actQueryStatus);
                    return true;
                }
                finalizeDiag(actBranch + "_not_active", actLastStatus, activeBefore, false, actQueryStatus);
                return false;
            }

            // 若外部（例如系统显示设置 / Win+P）已提前重新点亮该屏幕，直接同步清理内部账本即可
            size_t activeBefore = 0;
            if (IsTargetCurrentlyActiveUnlocked(normTargetKey, &activeBefore))
            {
                g_disconnectedTargets.erase(it);
                if (g_disconnectedTargets.empty())
                {
                    g_baselineActivePaths.clear();
                    g_baselineActiveModes.clear();
                    g_hasSoftDisconnectedDisplays.store(false, std::memory_order_release);
                }
                finalizeDiag("already_active", static_cast<int32_t>(ERROR_SUCCESS), activeBefore, true, static_cast<int32_t>(ERROR_SUCCESS), activeBefore);
                return true;
            }

            // 检查物理 HPD 是否已就绪（锁屏/UAC 报 QueryFailed，切源握手脉冲低电平期间报 Unavailable）
            auto const probe = ProbeTargetAvailabilityUnlocked(normTargetKey);
            if (probe.state == TargetAvailabilityState::QueryFailed)
            {
                finalizeDiag("query_failed", probe.lastStatus, activeBefore, false, probe.lastStatus, activeBefore);
                return false;
            }
            if (probe.state == TargetAvailabilityState::Unavailable)
            {
                finalizeDiag("hpd_unavailable", static_cast<int32_t>(ERROR_DEVICE_NOT_CONNECTED), activeBefore, false, probe.lastStatus, activeBefore);
                return false;
            }

            int32_t lastStatus = static_cast<int32_t>(ERROR_SUCCESS);
            int32_t verifyQueryStatus = static_cast<int32_t>(ERROR_SUCCESS);
            std::string branch = "baseline_exact_or_flex";

            auto verifyActiveAfterApply = [&](bool setSucceeded) -> bool {
                if (!setSucceeded) return false;
                return IsTargetCurrentlyActiveUnlocked(normTargetKey, nullptr, &verifyQueryStatus);
            };

            // 情形 1：当前仅这一台屏幕处于软断开态（重连后 0 台软断开）
            if (g_disconnectedTargets.size() == 1)
            {
                bool actuallyActive = false;
                if (!g_baselineActivePaths.empty())
                {
                    branch = "baseline_exact_or_flex";
                    bool const setOk = ApplySuppliedDisplayConfig(g_baselineActivePaths, g_baselineActiveModes, /*tryExactFirst=*/true, &lastStatus);
                    actuallyActive = verifyActiveAfterApply(setOk);
                }
                if (!actuallyActive)
                {
                    branch = "db_current";
                    LONG dbStatus = ::SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_USE_DATABASE_CURRENT);
                    lastStatus = static_cast<int32_t>(dbStatus);
                    actuallyActive = verifyActiveAfterApply(dbStatus == ERROR_SUCCESS);
                }
                if (!actuallyActive)
                {
                    std::string actBranch;
                    int32_t actLastStatus = static_cast<int32_t>(ERROR_SUCCESS);
                    int32_t actQueryStatus = static_cast<int32_t>(ERROR_SUCCESS);
                    actuallyActive = ActivateDetachedTargetUnlocked(normTargetKey, actBranch, actLastStatus, actQueryStatus);
                    branch = actBranch;
                    lastStatus = actLastStatus;
                    if (actQueryStatus != static_cast<int32_t>(ERROR_SUCCESS))
                    {
                        verifyQueryStatus = actQueryStatus;
                    }
                }
                if (!actuallyActive)
                {
                    // 严禁清理 g_disconnectedTargets，交由上层阶梯重试
                    finalizeDiag(branch + "_not_active", lastStatus, activeBefore, false, verifyQueryStatus);
                    return false;
                }

                g_disconnectedTargets.clear();
                g_baselineActivePaths.clear();
                g_baselineActiveModes.clear();
                g_hasSoftDisconnectedDisplays.store(false, std::memory_order_release);
                finalizeDiag(branch, lastStatus, activeBefore, true, verifyQueryStatus);
                return true;
            }

            // 情形 2：3+ 屏场景下仍有其他显示器保持软断开 -> 仅精确激活目标屏幕，绝不误唤醒仍处于异机的其他软断开屏
            bool actuallyActive = false;
            {
                std::unordered_set<std::wstring> remainingExcluded;
                for (auto const& [k, _] : g_disconnectedTargets)
                {
                    if (k != normTargetKey) remainingExcluded.insert(k);
                }
                std::vector<DISPLAYCONFIG_PATH_INFO> filteredPaths;
                std::vector<DISPLAYCONFIG_MODE_INFO> filteredModes;
                if (!g_baselineActivePaths.empty()
                    && BuildFilteredActiveConfig(g_baselineActivePaths, g_baselineActiveModes, remainingExcluded, filteredPaths, filteredModes))
                {
                    bool containsTarget = false;
                    for (auto const& p : filteredPaths)
                    {
                        if (NormalizeDevicePathKey(ResolvePathMonitorKey(p)) == normTargetKey)
                        {
                            containsTarget = true;
                            break;
                        }
                    }
                    if (containsTarget)
                    {
                        branch = "baseline_exact_or_flex";
                        bool const setOk = ApplySuppliedDisplayConfig(filteredPaths, filteredModes, /*tryExactFirst=*/true, &lastStatus);
                        actuallyActive = verifyActiveAfterApply(setOk);
                    }
                }
            }

            if (!actuallyActive)
            {
                SavedTargetTopology const& saved = it->second;
                std::vector<DISPLAYCONFIG_PATH_INFO> curActivePaths;
                std::vector<DISPLAYCONFIG_MODE_INFO> curActiveModes;
                std::vector<DISPLAYCONFIG_PATH_INFO> allPaths;
                std::vector<DISPLAYCONFIG_MODE_INFO> allModes;
                int32_t qStatus = static_cast<int32_t>(ERROR_SUCCESS);
                if (QueryCcdPathsAndModes(QDC_ONLY_ACTIVE_PATHS, curActivePaths, curActiveModes, &qStatus)
                    && QueryCcdPathsAndModes(QDC_ALL_PATHS, allPaths, allModes, &qStatus))
                {
                    auto isSourceUsed = [&](LUID const& adapterId, UINT32 sourceId) {
                        for (auto const& ap : curActivePaths)
                        {
                            if ((ap.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;
                            if (SameLuid(ap.sourceInfo.adapterId, adapterId) && ap.sourceInfo.id == sourceId)
                            {
                                return true;
                            }
                        }
                        return false;
                    };

                    bool hasZeroOrigin = false;
                    LONG maxActiveRight = 0;
                    for (auto const& ap : curActivePaths)
                    {
                        if (auto sIdx = GetPathSourceModeIdx(ap, curActiveModes.size()))
                        {
                            auto const& sm = curActiveModes[*sIdx];
                            if (sm.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
                            {
                                if (sm.sourceMode.position.x == 0 && sm.sourceMode.position.y == 0)
                                {
                                    hasZeroOrigin = true;
                                }
                                LONG rightEdge = sm.sourceMode.position.x + static_cast<LONG>(sm.sourceMode.width);
                                maxActiveRight = std::max(maxActiveRight, rightEdge);
                            }
                        }
                    }

                    DISPLAYCONFIG_PATH_INFO const* preferredCandidate = nullptr;
                    DISPLAYCONFIG_PATH_INFO const* fallbackCandidate = nullptr;
                    for (auto const& candidate : allPaths)
                    {
                        if ((candidate.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0) continue;
                        if (candidate.targetInfo.targetAvailable == FALSE) continue;
                        if (NormalizeDevicePathKey(ResolvePathMonitorKey(candidate)) != normTargetKey) continue;
                        if (isSourceUsed(candidate.sourceInfo.adapterId, candidate.sourceInfo.id)) continue;

                        if (SameLuid(candidate.sourceInfo.adapterId, saved.savedPath.sourceInfo.adapterId)
                            && candidate.sourceInfo.id == saved.savedPath.sourceInfo.id)
                        {
                            preferredCandidate = &candidate;
                            break;
                        }
                        if (!fallbackCandidate)
                        {
                            fallbackCandidate = &candidate;
                        }
                    }

                    DISPLAYCONFIG_PATH_INFO const* chosen = preferredCandidate ? preferredCandidate : fallbackCandidate;
                    if (chosen)
                    {
                        // 2a. 拼接完整保存的 sourceMode / targetMode / desktopMode 与旋转方向
                        {
                            branch = "targeted_saved";
                            auto nextPaths = curActivePaths;
                            auto nextModes = curActiveModes;
                            DISPLAYCONFIG_PATH_INFO newPath = *chosen;
                            newPath.flags = (saved.savedPath.flags | DISPLAYCONFIG_PATH_ACTIVE);
                            newPath.targetInfo.rotation = saved.savedPath.targetInfo.rotation;
                            newPath.targetInfo.scaling = saved.savedPath.targetInfo.scaling;
                            newPath.targetInfo.refreshRate = saved.savedPath.targetInfo.refreshRate;
                            newPath.targetInfo.scanLineOrdering = saved.savedPath.targetInfo.scanLineOrdering;

                            std::optional<UINT32> newSrcIdx;
                            if (saved.hasSourceMode)
                            {
                                DISPLAYCONFIG_MODE_INFO sm = saved.sourceMode;
                                sm.id = newPath.sourceInfo.id;
                                sm.adapterId = newPath.sourceInfo.adapterId;
                                if (hasZeroOrigin && sm.sourceMode.position.x == 0 && sm.sourceMode.position.y == 0)
                                {
                                    sm.sourceMode.position.x = (maxActiveRight > 0) ? maxActiveRight : 1920;
                                }
                                newSrcIdx = static_cast<UINT32>(nextModes.size());
                                nextModes.push_back(sm);
                            }
                            std::optional<UINT32> newTgtIdx;
                            if (saved.hasTargetMode)
                            {
                                DISPLAYCONFIG_MODE_INFO tm = saved.targetMode;
                                tm.id = newPath.targetInfo.id;
                                tm.adapterId = newPath.targetInfo.adapterId;
                                newTgtIdx = static_cast<UINT32>(nextModes.size());
                                nextModes.push_back(tm);
                            }
                            std::optional<UINT32> newDeskIdx;
                            if (saved.hasDesktopMode)
                            {
                                DISPLAYCONFIG_MODE_INFO dm = saved.desktopMode;
                                dm.id = newPath.targetInfo.id;
                                dm.adapterId = newPath.targetInfo.adapterId;
                                newDeskIdx = static_cast<UINT32>(nextModes.size());
                                nextModes.push_back(dm);
                            }

                            SetPathSourceModeIdx(newPath, newSrcIdx);
                            SetPathTargetModeIdx(newPath, newTgtIdx, newDeskIdx);
                            nextPaths.push_back(newPath);
                            bool const setOk = ApplySuppliedDisplayConfig(nextPaths, nextModes, /*tryExactFirst=*/false, &lastStatus);
                            actuallyActive = verifyActiveAfterApply(setOk);
                        }

                        // 2b. 若精确模式结构体不兼容或未生效，保留 DISPLAYCONFIG_PATH_ACTIVE + rotation 并交由 CCD 自动求解最佳模式
                        if (!actuallyActive)
                        {
                            branch = "targeted_auto";
                            auto nextPaths = curActivePaths;
                            auto nextModes = curActiveModes;
                            DISPLAYCONFIG_PATH_INFO autoPath = *chosen;
                            autoPath.flags |= DISPLAYCONFIG_PATH_ACTIVE;
                            autoPath.targetInfo.rotation = saved.savedPath.targetInfo.rotation;
                            SetPathSourceModeIdx(autoPath, std::nullopt);
                            SetPathTargetModeIdx(autoPath, std::nullopt, std::nullopt);
                            nextPaths.push_back(autoPath);
                            bool const setOk = ApplySuppliedDisplayConfig(nextPaths, nextModes, /*tryExactFirst=*/false, &lastStatus);
                            actuallyActive = verifyActiveAfterApply(setOk);
                        }
                    }
                }
                else
                {
                    verifyQueryStatus = qStatus;
                    lastStatus = qStatus;
                    branch = "targeted_query_failed";
                }
            }

            if (!actuallyActive)
            {
                // 严禁清理 g_disconnectedTargets，交由上层阶梯重试
                finalizeDiag(branch + "_not_active", lastStatus, activeBefore, false, verifyQueryStatus);
                return false;
            }

            g_disconnectedTargets.erase(it);
            g_hasSoftDisconnectedDisplays.store(!g_disconnectedTargets.empty(), std::memory_order_release);
            finalizeDiag(branch, lastStatus, activeBefore, true, verifyQueryStatus);
            return true;
        }

        int RotationFromCcd(DISPLAYCONFIG_ROTATION rot) noexcept
        {
            switch (rot)
            {
            case DISPLAYCONFIG_ROTATION_ROTATE90: return 90;
            case DISPLAYCONFIG_ROTATION_ROTATE180: return 180;
            case DISPLAYCONFIG_ROTATION_ROTATE270: return 270;
            case DISPLAYCONFIG_ROTATION_IDENTITY:
            default:
                return 0;
            }
        }

        int RotationFromDevMode(DWORD orientation) noexcept
        {
            switch (orientation)
            {
            case DMDO_90: return 90;
            case DMDO_180: return 180;
            case DMDO_270: return 270;
            case DMDO_DEFAULT:
            default:
                return 0;
            }
        }

        std::unordered_map<std::wstring, CcdTargetMeta> QueryCcdMetadata()
        {
            std::unordered_map<std::wstring, CcdTargetMeta> metaByGdiName;

            std::vector<DISPLAYCONFIG_PATH_INFO> paths;
            std::vector<DISPLAYCONFIG_MODE_INFO> modes;

            LONG status = ERROR_SUCCESS;
            for (int attempt = 0; attempt < 4; ++attempt)
            {
                UINT32 pathCount = 0;
                UINT32 modeCount = 0;
                status = ::GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
                if (status != ERROR_SUCCESS || pathCount == 0)
                {
                    return metaByGdiName;
                }
                paths.resize(pathCount);
                modes.resize(modeCount);
                status = ::QueryDisplayConfig(
                    QDC_ONLY_ACTIVE_PATHS,
                    &pathCount,
                    paths.data(),
                    &modeCount,
                    modes.data(),
                    nullptr);
                if (status == ERROR_SUCCESS)
                {
                    paths.resize(pathCount);
                    modes.resize(modeCount);
                    break;
                }
                if (status != ERROR_INSUFFICIENT_BUFFER)
                {
                    return metaByGdiName;
                }
            }
            if (status != ERROR_SUCCESS)
            {
                return metaByGdiName;
            }

            for (auto const& path : paths)
            {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName{};
                sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                sourceName.header.size = sizeof(sourceName);
                sourceName.header.adapterId = path.sourceInfo.adapterId;
                sourceName.header.id = path.sourceInfo.id;

                if (::DisplayConfigGetDeviceInfo(&sourceName.header) != ERROR_SUCCESS)
                {
                    continue;
                }

                std::wstring gdiName(sourceName.viewGdiDeviceName);
                if (gdiName.empty()) continue;

                CcdTargetMeta meta;
                meta.isBuiltin = IsBuiltinOutputTechnology(path.targetInfo.outputTechnology);
                meta.transportFamily = TransportFamilyFromCcd(path.targetInfo.outputTechnology);
                meta.rotationDegrees = RotationFromCcd(path.targetInfo.rotation);
                meta.adapterLuid = PackAdapterLuid(
                    static_cast<uint32_t>(path.targetInfo.adapterId.LowPart),
                    static_cast<int32_t>(path.targetInfo.adapterId.HighPart));
                meta.vidpnTargetId = static_cast<uint32_t>(path.targetInfo.id);
                meta.hasVidpnTargetId = true;

                if (path.targetInfo.refreshRate.Denominator != 0 && path.targetInfo.refreshRate.Numerator != 0)
                {
                    double hz = static_cast<double>(path.targetInfo.refreshRate.Numerator)
                        / static_cast<double>(path.targetInfo.refreshRate.Denominator);
                    if (std::isfinite(hz) && hz > 0.0)
                    {
                        meta.refreshRateHz = static_cast<int>(std::lround(hz));
                    }
                }

                if (auto srcIdx = GetPathSourceModeIdx(path, modes.size()))
                {
                    auto const& mode = modes[*srcIdx];
                    if (mode.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
                    {
                        meta.sourceWidth = static_cast<int>(mode.sourceMode.width);
                        meta.sourceHeight = static_cast<int>(mode.sourceMode.height);
                    }
                }

                DISPLAYCONFIG_TARGET_DEVICE_NAME targetName{};
                targetName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
                targetName.header.size = sizeof(targetName);
                targetName.header.adapterId = path.targetInfo.adapterId;
                targetName.header.id = path.targetInfo.id;

                if (::DisplayConfigGetDeviceInfo(&targetName.header) == ERROR_SUCCESS)
                {
                    if (targetName.flags.friendlyNameFromEdid || targetName.monitorFriendlyDeviceName[0] != L'\0')
                    {
                        meta.friendlyName = targetName.monitorFriendlyDeviceName;
                    }
                    if (targetName.monitorDevicePath[0] != L'\0')
                    {
                        meta.monitorDevicePath = targetName.monitorDevicePath;
                    }
                    if (!meta.isBuiltin && IsBuiltinOutputTechnology(targetName.outputTechnology))
                    {
                        meta.isBuiltin = true;
                    }
                    if (meta.transportFamily == DisplayTransportFamily::Unknown)
                    {
                        meta.transportFamily = TransportFamilyFromCcd(targetName.outputTechnology);
                    }
                    meta.connectorInstance = static_cast<uint32_t>(targetName.connectorInstance);
                    if (targetName.flags.edidIdsValid != 0)
                    {
                        meta.edidManufactureId = static_cast<uint16_t>(targetName.edidManufactureId);
                        meta.edidProductCodeId = static_cast<uint16_t>(targetName.edidProductCodeId);
                    }
                }

                // 同一 GDI 名称若存在克隆多目标，优先保留带 EDID 名称或外接信息的条目
                auto it = metaByGdiName.find(gdiName);
                if (it == metaByGdiName.end())
                {
                    metaByGdiName.emplace(std::move(gdiName), std::move(meta));
                }
                else
                {
                    auto& existing = it->second;
                    if (existing.friendlyName.empty() && !meta.friendlyName.empty())
                    {
                        existing.friendlyName = std::move(meta.friendlyName);
                    }
                    if (existing.monitorDevicePath.empty() && !meta.monitorDevicePath.empty())
                    {
                        existing.monitorDevicePath = std::move(meta.monitorDevicePath);
                        existing.adapterLuid = meta.adapterLuid;
                        existing.vidpnTargetId = meta.vidpnTargetId;
                        existing.hasVidpnTargetId = meta.hasVidpnTargetId;
                        existing.connectorInstance = meta.connectorInstance;
                        existing.edidManufactureId = meta.edidManufactureId;
                        existing.edidProductCodeId = meta.edidProductCodeId;
                    }
                    if (existing.transportFamily == DisplayTransportFamily::Unknown
                        && meta.transportFamily != DisplayTransportFamily::Unknown)
                    {
                        existing.transportFamily = meta.transportFamily;
                    }
                    if (existing.refreshRateHz <= 0 && meta.refreshRateHz > 0)
                    {
                        existing.refreshRateHz = meta.refreshRateHz;
                    }
                }
            }

            return metaByGdiName;
        }

        struct EnumContext
        {
            std::unordered_map<std::wstring, CcdTargetMeta> const* ccdMeta{ nullptr };
            std::vector<DisplayInfo>* out{ nullptr };
        };

        EdidPhysicalInfo ReadEdidPhysicalInfoFromRegistry(std::wstring_view stableKey)
        {
            auto parts = ExtractDisplayRegistryPathParts(stableKey);
            if (!parts.has_value())
            {
                return {};
            }

            std::wstring subKey = L"SYSTEM\\CurrentControlSet\\Enum\\DISPLAY\\"
                + parts->first + L"\\" + parts->second + L"\\Device Parameters";

            HKEY hKey = nullptr;
            if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, subKey.c_str(), 0, KEY_READ, &hKey) != ERROR_SUCCESS)
            {
                return {};
            }

            DWORD type = 0;
            DWORD size = 0;
            LSTATUS status = ::RegQueryValueExW(hKey, L"EDID", nullptr, &type, nullptr, &size);
            EdidPhysicalInfo parsed{};
            if (status == ERROR_SUCCESS && type == REG_BINARY && size >= 72 && size <= 4096)
            {
                std::vector<uint8_t> edid(size);
                if (::RegQueryValueExW(hKey, L"EDID", nullptr, &type, edid.data(), &size) == ERROR_SUCCESS)
                {
                    parsed = ParseEdidPhysicalInfo(edid.data(), size);
                }
            }
            ::RegCloseKey(hKey);
            return parsed;
        }

        std::wstring ReadDisplayContainerIdFromRegistry(std::wstring_view stableKey)
        {
            auto parts = ExtractDisplayRegistryPathParts(stableKey);
            if (!parts.has_value())
            {
                return {};
            }

            std::wstring subKey = L"SYSTEM\\CurrentControlSet\\Enum\\DISPLAY\\"
                + parts->first + L"\\" + parts->second;

            HKEY hKey = nullptr;
            if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, subKey.c_str(), 0, KEY_READ, &hKey) != ERROR_SUCCESS)
            {
                return {};
            }

            DWORD type = 0;
            DWORD size = 0;
            LSTATUS status = ::RegQueryValueExW(hKey, L"ContainerID", nullptr, &type, nullptr, &size);
            std::wstring normalized;
            if (status == ERROR_SUCCESS
                && (type == REG_SZ || type == REG_EXPAND_SZ)
                && size >= sizeof(wchar_t)
                && size <= 512u)
            {
                std::wstring buf((size + sizeof(wchar_t) - 1u) / sizeof(wchar_t), L'\0');
                DWORD readSize = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
                if (::RegQueryValueExW(
                        hKey,
                        L"ContainerID",
                        nullptr,
                        &type,
                        reinterpret_cast<LPBYTE>(buf.data()),
                        &readSize) == ERROR_SUCCESS)
                {
                    size_t const charCount = (std::min)(buf.size(), static_cast<size_t>(readSize / sizeof(wchar_t)));
                    buf.resize(charCount);
                    while (!buf.empty() && buf.back() == L'\0')
                    {
                        buf.pop_back();
                    }
                    normalized = NormalizeContainerId(buf);
                }
            }
            ::RegCloseKey(hKey);
            return normalized;
        }

        void QueryMonitorEffectiveDpi(HMONITOR hMonitor, UINT& outDpiX, UINT& outDpiY) noexcept
        {
            outDpiX = 96;
            outDpiY = 96;
            if (!hMonitor) return;
            using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
            static GetDpiForMonitorFn const s_fn = []() -> GetDpiForMonitorFn {
                HMODULE shcore = ::GetModuleHandleW(L"Shcore.dll");
                if (!shcore)
                {
                    shcore = ::LoadLibraryW(L"Shcore.dll");
                }
                if (!shcore) return nullptr;
                return reinterpret_cast<GetDpiForMonitorFn>(::GetProcAddress(shcore, "GetDpiForMonitor"));
            }();
            if (!s_fn) return;
            UINT dx = 96;
            UINT dy = 96;
            if (SUCCEEDED(s_fn(hMonitor, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx > 0 && dy > 0)
            {
                outDpiX = dx;
                outDpiY = dy;
            }
        }

        BOOL CALLBACK MonitorEnumProc(HMONITOR hMonitor, HDC, LPRECT, LPARAM lParam)
        {
            auto* ctx = reinterpret_cast<EnumContext*>(lParam);
            if (!ctx || !ctx->out) return FALSE;

            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (!::GetMonitorInfoW(hMonitor, &mi))
            {
                return TRUE;
            }

            DisplayInfo info;
            info.gdiDeviceName = mi.szDevice;
            info.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            info.bounds = Rect{ mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom };
            info.workArea = Rect{ mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom };
            info.pixelWidth = info.bounds.Width();
            info.pixelHeight = info.bounds.Height();

            if (ctx->ccdMeta)
            {
                auto it = ctx->ccdMeta->find(info.gdiDeviceName);
                if (it != ctx->ccdMeta->end())
                {
                    auto const& meta = it->second;
                    info.isBuiltin = meta.isBuiltin;
                    info.transportFamily = meta.transportFamily;
                    info.friendlyName = meta.friendlyName;
                    info.stableKey = meta.monitorDevicePath;
                    info.refreshRateHz = meta.refreshRateHz;
                    info.rotationDegrees = meta.rotationDegrees;
                    info.adapterLuid = meta.adapterLuid;
                    info.vidpnTargetId = meta.vidpnTargetId;
                    info.hasVidpnTargetId = meta.hasVidpnTargetId;
                    info.connectorInstance = meta.connectorInstance;
                    info.edidManufactureId = meta.edidManufactureId;
                    info.edidProductCodeId = meta.edidProductCodeId;
                    if (meta.sourceWidth > 0 && meta.sourceHeight > 0)
                    {
                        info.pixelWidth = meta.sourceWidth;
                        info.pixelHeight = meta.sourceHeight;
                        const auto [normPxW, normPxH] = NormalizeOrientedPixelSize(
                            info.pixelWidth, info.pixelHeight, info.bounds.Width(), info.bounds.Height(), info.rotationDegrees);
                        info.pixelWidth = normPxW;
                        info.pixelHeight = normPxH;
                    }
                }
            }

            // GDI DEVMODE 兜底刷新率与旋转角度
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (::EnumDisplaySettingsW(info.gdiDeviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm))
            {
                if (info.refreshRateHz <= 0 && dm.dmDisplayFrequency > 1)
                {
                    info.refreshRateHz = static_cast<int>(dm.dmDisplayFrequency);
                }
                if (info.rotationDegrees == 0 && (dm.dmFields & DM_DISPLAYORIENTATION) != 0)
                {
                    info.rotationDegrees = RotationFromDevMode(dm.dmDisplayOrientation);
                }
                if (info.pixelWidth <= 0 && dm.dmPelsWidth > 0)
                {
                    info.pixelWidth = static_cast<int>(dm.dmPelsWidth);
                }
                if (info.pixelHeight <= 0 && dm.dmPelsHeight > 0)
                {
                    info.pixelHeight = static_cast<int>(dm.dmPelsHeight);
                }
            }
            {
                const auto [normPxW, normPxH] = NormalizeOrientedPixelSize(
                    info.pixelWidth, info.pixelHeight, info.bounds.Width(), info.bounds.Height(), info.rotationDegrees);
                info.pixelWidth = normPxW;
                info.pixelHeight = normPxH;
            }

            if (info.stableKey.empty())
            {
                info.stableKey = info.gdiDeviceName;
            }
            info.isSmartMonitor = !info.isBuiltin && SmartMonitorCatalog::IsSupportedSmartMonitor(info.stableKey);
            if (info.friendlyName.empty())
            {
                info.friendlyName = info.isBuiltin
                    ? std::wstring(L"\u5185\u7F6E\u663E\u793A\u5668") // 内置显示器
                    : info.gdiDeviceName;
            }

            // 读取物理尺寸（mm）、EDID 32-bit 序列号、出厂周/年与 PnP ContainerID：EDID 注册表优先 -> GDI HORZSIZE/VERTSIZE -> 96 DPI 兜底
            auto edidMeta = ReadEdidPhysicalInfoFromRegistry(info.stableKey);
            info.edidSerialNumber = edidMeta.serialNumber;
            info.manufactureWeek = edidMeta.manufactureWeek;
            info.manufactureYear = edidMeta.manufactureYear;
            if (info.edidManufactureId == 0u || info.edidProductCodeId == 0u)
            {
                if (edidMeta.edidManufactureId != 0u && edidMeta.edidProductCodeId != 0u)
                {
                    info.edidManufactureId = edidMeta.edidManufactureId;
                    info.edidProductCodeId = edidMeta.edidProductCodeId;
                }
            }
            if (info.edidManufactureId == 0u || info.edidProductCodeId == 0u)
            {
                uint16_t encManuf = 0u;
                uint16_t encProd = 0u;
                if (TryEncodeEdidHardwareIdToRawIds(
                        SmartMonitorCatalog::ExtractEdidHardwareId(info.stableKey),
                        encManuf,
                        encProd))
                {
                    info.edidManufactureId = encManuf;
                    info.edidProductCodeId = encProd;
                }
            }
            info.containerId = ReadDisplayContainerIdFromRegistry(info.stableKey);
            double rawW = edidMeta.widthMm;
            double rawH = edidMeta.heightMm;
            if (!(rawW > 0.0 && rawH > 0.0))
            {
                if (HDC dc = ::CreateDCW(L"DISPLAY", info.gdiDeviceName.c_str(), nullptr, nullptr))
                {
                    int hMm = ::GetDeviceCaps(dc, HORZSIZE);
                    int vMm = ::GetDeviceCaps(dc, VERTSIZE);
                    ::DeleteDC(dc);
                    if (hMm >= 50 && vMm >= 50 && hMm <= 5000 && vMm <= 5000)
                    {
                        rawW = static_cast<double>(hMm);
                        rawH = static_cast<double>(vMm);
                    }
                }
            }
            if (!(rawW > 0.0 && rawH > 0.0))
            {
                UINT dpiX = 96;
                UINT dpiY = 96;
                QueryMonitorEffectiveDpi(hMonitor, dpiX, dpiY);
                auto [fbW, fbH] = ComputeFallbackSizeMmFromDpi(
                    info.bounds.Width(), info.bounds.Height(), dpiX, dpiY);
                rawW = fbW;
                rawH = fbH;
            }
            info.widthMm = rawW;
            info.heightMm = rawH;
            auto [ow, oh] = NormalizeOrientedSizeMm(
                rawW, rawH, info.bounds.Width(), info.bounds.Height(), info.rotationDegrees);
            info.orientedWidthMm = ow;
            info.orientedHeightMm = oh;

            ctx->out->push_back(std::move(info));
            return TRUE;
        }

        struct SavedGammaState
        {
            GammaRampData original{};
            GammaRampData workingBaseline{};
            GammaBaselineAnalysis baselineAnalysis{};
            bool blanked{ false };
            int brightnessPercent{ 100 };
        };

        // 零堆分配、零锁崩溃恢复槽位表（支持最多 16 块显示器同时记录基线 Gamma）
        struct EmergencyGammaSlot
        {
            std::atomic<bool> active{ false };
            wchar_t deviceName[64]{};
            GammaRampData original{};
        };

        constexpr size_t kMaxEmergencyGammaSlots = 16;
        std::array<EmergencyGammaSlot, kMaxEmergencyGammaSlots> g_emergencyGammaSlots{};
        std::atomic<bool> g_hasModifiedGamma{ false };

        std::mutex g_gammaMutex;
        std::unordered_map<std::wstring, SavedGammaState> g_savedRamps;
        std::unordered_set<std::wstring> g_gammaFailedDevices;

        // 调用方须持有 g_gammaMutex
        void SyncEmergencyGammaSlotsUnlocked() noexcept
        {
            size_t idx = 0;
            for (auto const& [deviceName, state] : g_savedRamps)
            {
                if (idx >= kMaxEmergencyGammaSlots) break;
                auto& slot = g_emergencyGammaSlots[idx];
                slot.active.store(false, std::memory_order_release);
                size_t copyLen = std::min(deviceName.size(), std::size(slot.deviceName) - 1);
                for (size_t k = 0; k < copyLen; ++k) slot.deviceName[k] = deviceName[k];
                slot.deviceName[copyLen] = L'\0';
                slot.original = state.original;
                slot.active.store(true, std::memory_order_release);
                ++idx;
            }
            for (; idx < kMaxEmergencyGammaSlots; ++idx)
            {
                g_emergencyGammaSlots[idx].active.store(false, std::memory_order_release);
                g_emergencyGammaSlots[idx].deviceName[0] = L'\0';
            }
            g_hasModifiedGamma.store(!g_savedRamps.empty(), std::memory_order_release);
        }
    } // namespace

    std::vector<DisplayInfo> EnumerateActiveDisplays()
    {
        auto ccdMeta = QueryCcdMetadata();
        std::vector<DisplayInfo> displays;
        EnumContext ctx{ &ccdMeta, &displays };
        ::EnumDisplayMonitors(nullptr, nullptr, &MonitorEnumProc, reinterpret_cast<LPARAM>(&ctx));

        PopulateSpatialTags(displays);
        std::sort(displays.begin(), displays.end(), CompareAllDisplayOrder);
        return displays;
    }

    std::vector<InactiveAvailableDisplay> QueryInactiveAvailableDisplays(
        bool* outQuerySucceeded,
        int32_t* outLastStatus)
    {
        if (outQuerySucceeded) *outQuerySucceeded = false;
        if (outLastStatus) *outLastStatus = static_cast<int32_t>(ERROR_SUCCESS);

        std::vector<DISPLAYCONFIG_PATH_INFO> activePaths;
        std::vector<DISPLAYCONFIG_MODE_INFO> activeModes;
        int32_t status = static_cast<int32_t>(ERROR_SUCCESS);
        if (!QueryCcdPathsAndModes(QDC_ONLY_ACTIVE_PATHS, activePaths, activeModes, &status))
        {
            if (outQuerySucceeded) *outQuerySucceeded = false;
            if (outLastStatus) *outLastStatus = status;
            return {};
        }

        std::vector<DISPLAYCONFIG_PATH_INFO> allPaths;
        std::vector<DISPLAYCONFIG_MODE_INFO> allModes;
        if (!QueryCcdPathsAndModes(QDC_ALL_PATHS, allPaths, allModes, &status))
        {
            if (outQuerySucceeded) *outQuerySucceeded = false;
            if (outLastStatus) *outLastStatus = status;
            return {};
        }

        std::unordered_set<std::wstring> activeNormKeys;
        activeNormKeys.reserve(activePaths.size());
        for (auto const& path : activePaths)
        {
            if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;
            std::wstring normKey = NormalizeDevicePathKey(ResolvePathMonitorKey(path));
            if (!normKey.empty())
            {
                activeNormKeys.insert(std::move(normKey));
            }
        }

        std::unordered_set<std::wstring> dbActiveNormKeys;
        {
            std::vector<DISPLAYCONFIG_PATH_INFO> dbPaths;
            std::vector<DISPLAYCONFIG_MODE_INFO> dbModes;
            if (QueryCcdPathsAndModes(QDC_DATABASE_CURRENT, dbPaths, dbModes))
            {
                for (auto const& path : dbPaths)
                {
                    if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;
                    std::wstring normKey = NormalizeDevicePathKey(ResolvePathMonitorKey(path));
                    if (!normKey.empty())
                    {
                        dbActiveNormKeys.insert(std::move(normKey));
                    }
                }
            }
        }

        std::unordered_set<std::wstring> seenInactiveNormKeys;
        std::vector<InactiveAvailableDisplay> result;
        for (auto const& path : allPaths)
        {
            if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0) continue;
            if (path.targetInfo.targetAvailable == FALSE) continue;

            DISPLAYCONFIG_TARGET_DEVICE_NAME targetName{};
            targetName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
            targetName.header.size = sizeof(targetName);
            targetName.header.adapterId = path.targetInfo.adapterId;
            targetName.header.id = path.targetInfo.id;
            if (::DisplayConfigGetDeviceInfo(&targetName.header) != ERROR_SUCCESS
                || targetName.monitorDevicePath[0] == L'\0')
            {
                continue;
            }

            std::wstring stableKey(targetName.monitorDevicePath);
            std::wstring normKey = NormalizeDevicePathKey(stableKey);
            if (normKey.empty()) continue;
            if (activeNormKeys.contains(normKey)) continue;
            if (!seenInactiveNormKeys.insert(normKey).second) continue;

            InactiveAvailableDisplay item;
            item.stableKey = std::move(stableKey);
            if (targetName.flags.friendlyNameFromEdid || targetName.monitorFriendlyDeviceName[0] != L'\0')
            {
                item.friendlyName = targetName.monitorFriendlyDeviceName;
            }
            item.isBuiltin = IsBuiltinOutputTechnology(path.targetInfo.outputTechnology)
                || IsBuiltinOutputTechnology(targetName.outputTechnology);
            item.transportFamily = TransportFamilyFromCcd(path.targetInfo.outputTechnology);
            if (item.transportFamily == DisplayTransportFamily::Unknown)
            {
                item.transportFamily = TransportFamilyFromCcd(targetName.outputTechnology);
            }
            item.isSmartMonitor = !item.isBuiltin && SmartMonitorCatalog::IsSupportedSmartMonitor(item.stableKey);
            item.activeInDatabase = dbActiveNormKeys.contains(normKey);
            item.adapterLuid = PackAdapterLuid(
                static_cast<uint32_t>(path.targetInfo.adapterId.LowPart),
                static_cast<int32_t>(path.targetInfo.adapterId.HighPart));
            item.vidpnTargetId = static_cast<uint32_t>(path.targetInfo.id);
            item.hasVidpnTargetId = true;
            item.connectorInstance = static_cast<uint32_t>(targetName.connectorInstance);
            if (targetName.flags.edidIdsValid != 0)
            {
                item.edidManufactureId = static_cast<uint16_t>(targetName.edidManufactureId);
                item.edidProductCodeId = static_cast<uint16_t>(targetName.edidProductCodeId);
            }
            auto const edidMeta = ReadEdidPhysicalInfoFromRegistry(item.stableKey);
            item.edidSerialNumber = edidMeta.serialNumber;
            item.manufactureWeek = edidMeta.manufactureWeek;
            item.manufactureYear = edidMeta.manufactureYear;
            if (item.edidManufactureId == 0u || item.edidProductCodeId == 0u)
            {
                if (edidMeta.edidManufactureId != 0u && edidMeta.edidProductCodeId != 0u)
                {
                    item.edidManufactureId = edidMeta.edidManufactureId;
                    item.edidProductCodeId = edidMeta.edidProductCodeId;
                }
            }
            if (item.edidManufactureId == 0u || item.edidProductCodeId == 0u)
            {
                uint16_t encManuf = 0u;
                uint16_t encProd = 0u;
                if (TryEncodeEdidHardwareIdToRawIds(
                        SmartMonitorCatalog::ExtractEdidHardwareId(item.stableKey),
                        encManuf,
                        encProd))
                {
                    item.edidManufactureId = encManuf;
                    item.edidProductCodeId = encProd;
                }
            }
            item.widthMm = edidMeta.widthMm;
            item.heightMm = edidMeta.heightMm;
            item.containerId = ReadDisplayContainerIdFromRegistry(item.stableKey);
            result.push_back(std::move(item));
        }

        std::sort(result.begin(), result.end(), [](InactiveAvailableDisplay const& a, InactiveAvailableDisplay const& b) {
            return a.stableKey < b.stableKey;
        });

        if (outQuerySucceeded) *outQuerySucceeded = true;
        if (outLastStatus) *outLastStatus = static_cast<int32_t>(ERROR_SUCCESS);
        return result;
    }

    std::optional<DisplayInfo> DisplayAtPoint(int screenX, int screenY)
    {
        auto displays = EnumerateActiveDisplays();
        POINT pt{ screenX, screenY };
        if (HMONITOR hMon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONULL))
        {
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(hMon, &mi))
            {
                std::wstring devName(mi.szDevice);
                for (auto const& d : displays)
                {
                    if (d.gdiDeviceName == devName)
                    {
                        return d;
                    }
                }
            }
        }
        return FindDisplayAtPoint(displays, screenX, screenY);
    }

    std::optional<DisplayInfo> DisplayAtCursor()
    {
        POINT pt{};
        if (!::GetCursorPos(&pt))
        {
            return std::nullopt;
        }
        return DisplayAtPoint(pt.x, pt.y);
    }

    bool IsDisplayAdvancedColorEnabled(std::wstring const& gdiDeviceName) noexcept
    {
        return AlphaDimmingOverlay::QueryDisplayAdvancedColorEnabled(gdiDeviceName);
    }

    GammaBlanker& GammaBlanker::Instance() noexcept
    {
        static GammaBlanker instance;
        return instance;
    }

    bool GammaBlanker::HasModifiedGammaAtomic() noexcept
    {
        return g_hasModifiedGamma.load(std::memory_order_acquire);
    }

    void GammaBlanker::EmergencyRestoreAllAtomic() noexcept
    {
        if (!g_hasModifiedGamma.load(std::memory_order_acquire))
        {
            return;
        }
        for (size_t i = 0; i < kMaxEmergencyGammaSlots; ++i)
        {
            auto& slot = g_emergencyGammaSlots[i];
            if (!slot.active.load(std::memory_order_acquire)) continue;
            if (slot.deviceName[0] == L'\0') continue;
            if (HDC dc = ::CreateDCW(L"DISPLAY", slot.deviceName, nullptr, nullptr))
            {
                ::SetDeviceGammaRamp(dc, slot.original.data());
                ::DeleteDC(dc);
            }
            slot.active.store(false, std::memory_order_release);
        }
        g_hasModifiedGamma.store(false, std::memory_order_release);
    }

    GammaBlanker::~GammaBlanker()
    {
        RestoreAll();
    }

    bool GammaBlanker::Blank(std::wstring const& gdiDeviceName)
    {
        if (gdiDeviceName.empty()) return false;

        // Tier 3 守卫：仅在 SDR 下允许启用 Gamma LUT；HDR 开启时立即返回 false 交由高层降级至 Tier 4 Alpha 遮罩
        if (IsDisplayAdvancedColorEnabled(gdiDeviceName))
        {
            std::lock_guard<std::mutex> lock(g_gammaMutex);
            g_gammaFailedDevices.insert(gdiDeviceName);
            return false;
        }

        std::lock_guard<std::mutex> lock(g_gammaMutex);
        HDC dc = ::CreateDCW(L"DISPLAY", gdiDeviceName.c_str(), nullptr, nullptr);
        if (!dc)
        {
            g_gammaFailedDevices.insert(gdiDeviceName);
            return false;
        }

        auto it = g_savedRamps.find(gdiDeviceName);
        bool const alreadySaved = (it != g_savedRamps.end());
        SavedGammaState newState{};
        if (!alreadySaved)
        {
            static_assert(sizeof(GammaRampData) == sizeof(WORD) * 3 * 256);
            GammaRampData captured{};
            if (!::GetDeviceGammaRamp(dc, captured.data()))
            {
                ::DeleteDC(dc);
                g_gammaFailedDevices.insert(gdiDeviceName);
                return false;
            }
            newState.workingBaseline = SelectSafeGammaBaseline(captured, &newState.baselineAnalysis);
            newState.original = newState.baselineAnalysis.isValid ? captured : BuildIdentityGammaRamp();
        }

        GammaRampData zeroRamp = ScaleGammaRamp(
            alreadySaved ? it->second.workingBaseline : newState.workingBaseline, 0, /*blanked=*/true);
        BOOL ok = ::SetDeviceGammaRamp(dc, zeroRamp.data());
        ::DeleteDC(dc);

        if (!ok)
        {
            g_gammaFailedDevices.insert(gdiDeviceName);
            return false;
        }

        g_gammaFailedDevices.erase(gdiDeviceName);
        if (!alreadySaved)
        {
            newState.blanked = true;
            newState.brightnessPercent = 100;
            g_savedRamps.emplace(gdiDeviceName, newState);
        }
        else
        {
            it->second.blanked = true;
        }
        SyncEmergencyGammaSlotsUnlocked();
        return true;
    }

    bool GammaBlanker::SetBrightness(std::wstring const& gdiDeviceName, int brightnessPercent)
    {
        if (gdiDeviceName.empty()) return false;
        int const clamped = std::clamp(brightnessPercent, 0, 100);

        if (clamped < 100 && IsDisplayAdvancedColorEnabled(gdiDeviceName))
        {
            std::lock_guard<std::mutex> lock(g_gammaMutex);
            g_gammaFailedDevices.insert(gdiDeviceName);
            return false;
        }

        std::lock_guard<std::mutex> lock(g_gammaMutex);
        auto it = g_savedRamps.find(gdiDeviceName);

        // 100% 且未修改过：无需写 GDI，直接成功
        if (clamped >= 100 && it == g_savedRamps.end())
        {
            return true;
        }

        HDC dc = ::CreateDCW(L"DISPLAY", gdiDeviceName.c_str(), nullptr, nullptr);
        if (!dc)
        {
            g_gammaFailedDevices.insert(gdiDeviceName);
            return false;
        }

        if (clamped >= 100 && it != g_savedRamps.end())
        {
            BOOL ok = ::SetDeviceGammaRamp(dc, it->second.original.data());
            ::DeleteDC(dc);
            if (!ok)
            {
                g_gammaFailedDevices.insert(gdiDeviceName);
                return false;
            }
            g_gammaFailedDevices.erase(gdiDeviceName);
            g_savedRamps.erase(it);
            SyncEmergencyGammaSlotsUnlocked();
            return true;
        }

        bool const alreadySaved = (it != g_savedRamps.end());
        SavedGammaState newState{};
        if (!alreadySaved)
        {
            GammaRampData captured{};
            if (!::GetDeviceGammaRamp(dc, captured.data()))
            {
                ::DeleteDC(dc);
                g_gammaFailedDevices.insert(gdiDeviceName);
                return false;
            }
            newState.workingBaseline = SelectSafeGammaBaseline(captured, &newState.baselineAnalysis);
            newState.original = newState.baselineAnalysis.isValid ? captured : BuildIdentityGammaRamp();
        }

        GammaRampData const& baseline = alreadySaved ? it->second.workingBaseline : newState.workingBaseline;
        GammaRampData targetRamp = ScaleGammaRamp(baseline, clamped, /*blanked=*/false);
        BOOL ok = ::SetDeviceGammaRamp(dc, targetRamp.data());
        ::DeleteDC(dc);

        if (!ok)
        {
            g_gammaFailedDevices.insert(gdiDeviceName);
            return false;
        }

        g_gammaFailedDevices.erase(gdiDeviceName);
        if (!alreadySaved)
        {
            newState.blanked = false;
            newState.brightnessPercent = clamped;
            g_savedRamps.emplace(gdiDeviceName, newState);
        }
        else
        {
            it->second.blanked = false;
            it->second.brightnessPercent = clamped;
        }
        SyncEmergencyGammaSlotsUnlocked();
        return true;
    }

    int GammaBlanker::CurrentBrightness(std::wstring const& gdiDeviceName) const
    {
        std::lock_guard<std::mutex> lock(g_gammaMutex);
        auto it = g_savedRamps.find(gdiDeviceName);
        if (it == g_savedRamps.end()) return 100;
        return it->second.blanked ? 0 : it->second.brightnessPercent;
    }

    bool GammaBlanker::Restore(std::wstring const& gdiDeviceName)
    {
        if (gdiDeviceName.empty()) return false;

        std::lock_guard<std::mutex> lock(g_gammaMutex);
        auto it = g_savedRamps.find(gdiDeviceName);
        if (it == g_savedRamps.end()) return false;

        HDC dc = ::CreateDCW(L"DISPLAY", gdiDeviceName.c_str(), nullptr, nullptr);
        if (!dc)
        {
            g_savedRamps.erase(it);
            SyncEmergencyGammaSlotsUnlocked();
            return false;
        }

        BOOL ok = ::SetDeviceGammaRamp(dc, it->second.original.data());
        ::DeleteDC(dc);
        g_savedRamps.erase(it);
        SyncEmergencyGammaSlotsUnlocked();
        return ok != FALSE;
    }

    void GammaBlanker::RestoreAll()
    {
        std::unordered_map<std::wstring, SavedGammaState> toRestore;
        {
            std::lock_guard<std::mutex> lock(g_gammaMutex);
            toRestore.swap(g_savedRamps);
            SyncEmergencyGammaSlotsUnlocked();
        }

        for (auto& [deviceName, state] : toRestore)
        {
            if (HDC dc = ::CreateDCW(L"DISPLAY", deviceName.c_str(), nullptr, nullptr))
            {
                ::SetDeviceGammaRamp(dc, state.original.data());
                ::DeleteDC(dc);
            }
        }
    }

    bool GammaBlanker::IsBlanked(std::wstring const& gdiDeviceName) const
    {
        std::lock_guard<std::mutex> lock(g_gammaMutex);
        auto it = g_savedRamps.find(gdiDeviceName);
        return it != g_savedRamps.end() && it->second.blanked;
    }

    bool GammaBlanker::IsModified(std::wstring const& gdiDeviceName) const
    {
        std::lock_guard<std::mutex> lock(g_gammaMutex);
        return g_savedRamps.find(gdiDeviceName) != g_savedRamps.end();
    }

    bool GammaBlanker::HasNonLinearBaseline(std::wstring const& gdiDeviceName) const
    {
        std::lock_guard<std::mutex> lock(g_gammaMutex);
        auto it = g_savedRamps.find(gdiDeviceName);
        return it != g_savedRamps.end() && !it->second.baselineAnalysis.isNearLinear;
    }

    bool GammaBlanker::LastWriteFailed(std::wstring const& gdiDeviceName) const
    {
        std::lock_guard<std::mutex> lock(g_gammaMutex);
        return g_gammaFailedDevices.contains(gdiDeviceName);
    }

    CcdSoftDisconnectManager& CcdSoftDisconnectManager::Instance() noexcept
    {
        static CcdSoftDisconnectManager instance;
        return instance;
    }

    bool CcdSoftDisconnectManager::HasDisconnectedDisplaysAtomic() noexcept
    {
        return g_hasSoftDisconnectedDisplays.load(std::memory_order_acquire);
    }

    CcdSoftDisconnectManager::~CcdSoftDisconnectManager()
    {
        RestoreAll();
    }

    TargetAvailabilityProbe CcdSoftDisconnectManager::ProbeTargetAvailability(std::wstring const& stableKey) const
    {
        return ProbeTargetAvailabilityUnlocked(NormalizeDevicePathKey(stableKey));
    }

    size_t CcdSoftDisconnectManager::TrackedCount() const noexcept
    {
        try
        {
            std::lock_guard<std::mutex> lock(g_ccdMutex);
            return g_disconnectedTargets.size();
        }
        catch (...)
        {
            return 0;
        }
    }

    bool CcdSoftDisconnectManager::IsTargetPhysicallyAvailable(std::wstring const& stableKey) const
    {
        return ProbeTargetAvailability(stableKey).state == TargetAvailabilityState::Available;
    }

    bool CcdSoftDisconnectManager::IsSoftDisconnected(std::wstring const& stableKey) const
    {
        std::wstring normKey = NormalizeDevicePathKey(stableKey);
        if (normKey.empty()) return false;
        std::lock_guard<std::mutex> lock(g_ccdMutex);
        return g_disconnectedTargets.contains(normKey);
    }

    bool CcdSoftDisconnectManager::SoftDisconnect(
        std::wstring const& stableKey,
        CcdOperationDiagnostics* outDiag)
    {
        auto const startTime = std::chrono::steady_clock::now();
        if (outDiag)
        {
            *outDiag = CcdOperationDiagnostics{};
        }
        auto finalizeDiag = [&](
            std::string const& branch,
            int32_t lastStatus,
            size_t beforeCount,
            bool targetActiveAfter = false,
            int32_t queryStatus = static_cast<int32_t>(ERROR_SUCCESS),
            std::optional<size_t> afterCount = std::nullopt) {
            if (!outDiag) return;
            auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - startTime).count();
            outDiag->elapsedMs = (elapsed > 0) ? static_cast<uint64_t>(elapsed) : 0ULL;
            outDiag->branch = branch;
            outDiag->lastStatus = lastStatus;
            outDiag->activePathsBefore = beforeCount;
            outDiag->activePathsAfter = afterCount.has_value() ? *afterCount : QueryActivePathCountUnlocked();
            outDiag->targetActiveAfter = targetActiveAfter;
            outDiag->queryStatus = queryStatus;
        };

        std::wstring const normTargetKey = NormalizeDevicePathKey(stableKey);
        if (normTargetKey.empty())
        {
            finalizeDiag("invalid_key", static_cast<int32_t>(ERROR_INVALID_PARAMETER), 0, false, static_cast<int32_t>(ERROR_INVALID_PARAMETER), 0);
            return false;
        }

        std::lock_guard<std::mutex> lock(g_ccdMutex);
        if (g_disconnectedTargets.contains(normTargetKey))
        {
            size_t activeCount = 0;
            int32_t qStatus = static_cast<int32_t>(ERROR_SUCCESS);
            bool const currentlyActive = IsTargetCurrentlyActiveUnlocked(normTargetKey, &activeCount, &qStatus);
            finalizeDiag("already_disconnected", static_cast<int32_t>(ERROR_SUCCESS), activeCount, currentlyActive, qStatus, activeCount);
            return !currentlyActive;
        }

        std::vector<DISPLAYCONFIG_PATH_INFO> activePaths;
        std::vector<DISPLAYCONFIG_MODE_INFO> activeModes;
        int32_t queryStatus = static_cast<int32_t>(ERROR_SUCCESS);
        if (!QueryCcdPathsAndModes(QDC_ONLY_ACTIVE_PATHS, activePaths, activeModes, &queryStatus))
        {
            int32_t const reportedStatus = (queryStatus != static_cast<int32_t>(ERROR_SUCCESS))
                ? queryStatus
                : static_cast<int32_t>(ERROR_GEN_FAILURE);
            finalizeDiag("query_failed", reportedStatus, 0, false, queryStatus, 0);
            return false;
        }
        size_t const activeBefore = CountActivePaths(activePaths);

        // 查找目标显示器的活跃路径，同时统计排除该目标后剩余的唯一活跃物理屏数量（< 1 严禁断开！）
        std::optional<size_t> matchedPathIndex;
        std::unordered_set<std::wstring> remainingUniqueMonitors;
        for (size_t i = 0; i < activePaths.size(); ++i)
        {
            auto const& path = activePaths[i];
            if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;
            std::wstring normKey = NormalizeDevicePathKey(ResolvePathMonitorKey(path));
            if (normKey == normTargetKey)
            {
                if (!matchedPathIndex.has_value())
                {
                    matchedPathIndex = i;
                }
            }
            else if (!normKey.empty())
            {
                remainingUniqueMonitors.insert(normKey);
            }
        }

        if (!matchedPathIndex.has_value() || remainingUniqueMonitors.size() < 1)
        {
            finalizeDiag("headless_or_missing", static_cast<int32_t>(ERROR_INVALID_PARAMETER), activeBefore, matchedPathIndex.has_value(), static_cast<int32_t>(ERROR_SUCCESS), activeBefore);
            return false;
        }

        // 保存断开该显示器前的拓扑快照（含横竖屏 rotation、刷新率及 Win10/11 VirtualMode 联合体索引指向的 Mode 结构）
        auto const& targetPath = activePaths[*matchedPathIndex];
        SavedTargetTopology saved;
        saved.originalStableKey = stableKey;
        saved.savedPath = targetPath;
        if (auto srcIdx = GetPathSourceModeIdx(targetPath, activeModes.size()))
        {
            saved.hasSourceMode = true;
            saved.sourceMode = activeModes[*srcIdx];
        }
        if (auto tgtIdx = GetPathTargetModeIdx(targetPath, activeModes.size()))
        {
            saved.hasTargetMode = true;
            saved.targetMode = activeModes[*tgtIdx];
        }
        if (auto deskIdx = GetPathDesktopModeIdx(targetPath, activeModes.size()))
        {
            saved.hasDesktopMode = true;
            saved.desktopMode = activeModes[*deskIdx];
        }

        std::unordered_set<std::wstring> excludedKeys{ normTargetKey };
        std::vector<DISPLAYCONFIG_PATH_INFO> nextPaths;
        std::vector<DISPLAYCONFIG_MODE_INFO> nextModes;
        size_t remainingCount = 0;
        if (!BuildFilteredActiveConfig(activePaths, activeModes, excludedKeys, nextPaths, nextModes, &remainingCount)
            || remainingCount < 1)
        {
            finalizeDiag("filter_failed", static_cast<int32_t>(ERROR_INVALID_PARAMETER), activeBefore, true, static_cast<int32_t>(ERROR_SUCCESS), activeBefore);
            return false;
        }

        int32_t lastStatus = static_cast<int32_t>(ERROR_SUCCESS);
        std::string branch = "exact";
        bool applied = ApplySuppliedDisplayConfig(nextPaths, nextModes, /*tryExactFirst=*/true, &lastStatus);
        if (!applied)
        {
            // 驱动兼容兜底：基于 QDC_ALL_PATHS 显式清除目标路径 DISPLAYCONFIG_PATH_ACTIVE 与模式索引
            branch = "all_paths_fallback";
            std::vector<DISPLAYCONFIG_PATH_INFO> allPaths;
            std::vector<DISPLAYCONFIG_MODE_INFO> allModes;
            int32_t fallbackQueryStatus = static_cast<int32_t>(ERROR_SUCCESS);
            if (QueryCcdPathsAndModes(QDC_ALL_PATHS, allPaths, allModes, &fallbackQueryStatus))
            {
                for (auto& path : allPaths)
                {
                    if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;
                    if (NormalizeDevicePathKey(ResolvePathMonitorKey(path)) == normTargetKey)
                    {
                        path.flags &= ~DISPLAYCONFIG_PATH_ACTIVE;
                        SetPathSourceModeIdx(path, std::nullopt);
                        SetPathTargetModeIdx(path, std::nullopt, std::nullopt);
                    }
                }
                EnsurePrimaryZeroOrigin(allPaths, allModes);
                applied = ApplySuppliedDisplayConfig(allPaths, allModes, /*tryExactFirst=*/false, &lastStatus);
            }
            else
            {
                queryStatus = fallbackQueryStatus;
            }
        }

        if (!applied)
        {
            finalizeDiag(branch, lastStatus, activeBefore, true, queryStatus);
            return false;
        }

        if (g_disconnectedTargets.empty())
        {
            g_baselineActivePaths = std::move(activePaths);
            g_baselineActiveModes = std::move(activeModes);
        }
        g_disconnectedTargets[normTargetKey] = std::move(saved);
        g_hasSoftDisconnectedDisplays.store(true, std::memory_order_release);
        finalizeDiag(branch, lastStatus, activeBefore, false, queryStatus);
        return true;
    }

    bool CcdSoftDisconnectManager::SoftReconnect(
        std::wstring const& stableKey,
        CcdOperationDiagnostics* outDiag)
    {
        auto const startTime = std::chrono::steady_clock::now();
        if (outDiag)
        {
            *outDiag = CcdOperationDiagnostics{};
        }

        std::wstring const normTargetKey = NormalizeDevicePathKey(stableKey);
        if (normTargetKey.empty())
        {
            if (outDiag)
            {
                outDiag->branch = "invalid_key";
                outDiag->lastStatus = static_cast<int32_t>(ERROR_INVALID_PARAMETER);
                outDiag->queryStatus = static_cast<int32_t>(ERROR_INVALID_PARAMETER);
                outDiag->targetActiveAfter = false;
            }
            return false;
        }

        std::lock_guard<std::mutex> lock(g_ccdMutex);
        return SoftReconnectUnlocked(normTargetKey, startTime, outDiag);
    }

    bool CcdSoftDisconnectManager::EnsureTargetActive(
        std::wstring const& stableKey,
        CcdOperationDiagnostics* outDiag)
    {
        auto const startTime = std::chrono::steady_clock::now();
        if (outDiag)
        {
            *outDiag = CcdOperationDiagnostics{};
        }

        auto finalizeDiag = [&](
            std::string const& branch,
            int32_t lastStatus,
            size_t beforeCount,
            bool targetActiveAfter,
            int32_t queryStatus = static_cast<int32_t>(ERROR_SUCCESS),
            std::optional<size_t> afterCount = std::nullopt) {
            if (!outDiag) return;
            auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - startTime).count();
            outDiag->elapsedMs = (elapsed > 0) ? static_cast<uint64_t>(elapsed) : 0ULL;
            outDiag->branch = branch;
            outDiag->lastStatus = lastStatus;
            outDiag->activePathsBefore = beforeCount;
            outDiag->activePathsAfter = afterCount.has_value() ? *afterCount : QueryActivePathCountUnlocked();
            outDiag->targetActiveAfter = targetActiveAfter;
            outDiag->queryStatus = queryStatus;
        };

        std::wstring const normTargetKey = NormalizeDevicePathKey(stableKey);
        if (normTargetKey.empty())
        {
            finalizeDiag("invalid_key", static_cast<int32_t>(ERROR_INVALID_PARAMETER), 0, false, static_cast<int32_t>(ERROR_INVALID_PARAMETER), 0);
            return false;
        }

        std::lock_guard<std::mutex> lock(g_ccdMutex);
        size_t activeBefore = 0;
        if (IsTargetCurrentlyActiveUnlocked(normTargetKey, &activeBefore))
        {
            auto it = g_disconnectedTargets.find(normTargetKey);
            if (it != g_disconnectedTargets.end())
            {
                g_disconnectedTargets.erase(it);
                if (g_disconnectedTargets.empty())
                {
                    g_baselineActivePaths.clear();
                    g_baselineActiveModes.clear();
                    g_hasSoftDisconnectedDisplays.store(false, std::memory_order_release);
                }
            }
            finalizeDiag("already_active", static_cast<int32_t>(ERROR_SUCCESS), activeBefore, true, static_cast<int32_t>(ERROR_SUCCESS), activeBefore);
            return true;
        }

        if (g_disconnectedTargets.contains(normTargetKey))
        {
            return SoftReconnectUnlocked(normTargetKey, startTime, outDiag);
        }

        auto const probe = ProbeTargetAvailabilityUnlocked(normTargetKey);
        if (probe.state == TargetAvailabilityState::QueryFailed)
        {
            finalizeDiag("query_failed", probe.lastStatus, activeBefore, false, probe.lastStatus, activeBefore);
            return false;
        }
        if (probe.state == TargetAvailabilityState::Unavailable)
        {
            finalizeDiag("hpd_unavailable", static_cast<int32_t>(ERROR_DEVICE_NOT_CONNECTED), activeBefore, false, probe.lastStatus, activeBefore);
            return false;
        }

        std::string actBranch;
        int32_t actLastStatus = static_cast<int32_t>(ERROR_SUCCESS);
        int32_t actQueryStatus = static_cast<int32_t>(ERROR_SUCCESS);
        if (ActivateDetachedTargetUnlocked(normTargetKey, actBranch, actLastStatus, actQueryStatus))
        {
            finalizeDiag(actBranch, actLastStatus, activeBefore, true, actQueryStatus);
            return true;
        }
        finalizeDiag(actBranch + "_not_active", actLastStatus, activeBefore, false, actQueryStatus);
        return false;
    }

    void CcdSoftDisconnectManager::ForgetDisconnected(std::wstring const& stableKey) noexcept
    {
        try
        {
            std::wstring normKey = NormalizeDevicePathKey(stableKey);
            if (normKey.empty()) return;
            std::lock_guard<std::mutex> lock(g_ccdMutex);
            g_disconnectedTargets.erase(normKey);
            if (g_disconnectedTargets.empty())
            {
                g_baselineActivePaths.clear();
                g_baselineActiveModes.clear();
                g_hasSoftDisconnectedDisplays.store(false, std::memory_order_release);
            }
        }
        catch (...)
        {
        }
    }

    void CcdSoftDisconnectManager::RestoreAll() noexcept
    {
        try
        {
            std::lock_guard<std::mutex> lock(g_ccdMutex);
            if (g_disconnectedTargets.empty() && !g_hasSoftDisconnectedDisplays.load(std::memory_order_acquire))
            {
                return;
            }

            bool restored = false;
            if (!g_baselineActivePaths.empty())
            {
                restored = ApplySuppliedDisplayConfig(g_baselineActivePaths, g_baselineActiveModes, /*tryExactFirst=*/true);
            }
            if (!restored)
            {
                ::SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_USE_DATABASE_CURRENT);
            }

            g_disconnectedTargets.clear();
            g_baselineActivePaths.clear();
            g_baselineActiveModes.clear();
            g_hasSoftDisconnectedDisplays.store(false, std::memory_order_release);
        }
        catch (...)
        {
            ::SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_USE_DATABASE_CURRENT);
            g_hasSoftDisconnectedDisplays.store(false, std::memory_order_release);
        }
    }

    bool ApplyDisplayOrigins(std::vector<DisplayOriginUpdate> const& updates)
    {
        if (updates.size() <= 1)
        {
            return true;
        }
        bool anyStaged = false;
        for (auto const& u : updates)
        {
            if (u.gdiDeviceName.empty()) continue;
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (!::EnumDisplaySettingsExW(u.gdiDeviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm, 0))
            {
                return false;
            }
            dm.dmFields = DM_POSITION;
            dm.dmPosition.x = static_cast<LONG>(u.osX);
            dm.dmPosition.y = static_cast<LONG>(u.osY);
            LONG rc = ::ChangeDisplaySettingsExW(
                u.gdiDeviceName.c_str(),
                &dm,
                nullptr,
                CDS_UPDATEREGISTRY | CDS_NORESET,
                nullptr);
            if (rc != DISP_CHANGE_SUCCESSFUL)
            {
                return false;
            }
            anyStaged = true;
        }
        if (!anyStaged)
        {
            return false;
        }
        LONG commit = ::ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
        return commit == DISP_CHANGE_SUCCESSFUL;
    }

    bool ApplyDisplayOriginsCcd(std::vector<DisplayOriginUpdate> const& updates, bool saveToDatabase)
    {
        if (updates.size() <= 1)
        {
            return true;
        }

        std::unordered_map<std::wstring, DisplayOriginUpdate const*> updateByDevice;
        updateByDevice.reserve(updates.size());
        for (auto const& u : updates)
        {
            std::wstring normDev = NormalizeDevicePathKey(u.gdiDeviceName);
            if (!normDev.empty())
            {
                updateByDevice[std::move(normDev)] = &u;
            }
        }
        if (updateByDevice.empty())
        {
            return false;
        }

        std::vector<DISPLAYCONFIG_PATH_INFO> paths;
        std::vector<DISPLAYCONFIG_MODE_INFO> modes;
        if (!QueryCcdPathsAndModes(QDC_ONLY_ACTIVE_PATHS, paths, modes) || paths.empty() || modes.empty())
        {
            return ApplyDisplayOrigins(updates);
        }

        size_t matchedSources = 0;
        std::unordered_set<UINT32> updatedSourceModeIndices;
        for (auto const& path : paths)
        {
            if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) continue;

            DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName{};
            sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            sourceName.header.size = sizeof(sourceName);
            sourceName.header.adapterId = path.sourceInfo.adapterId;
            sourceName.header.id = path.sourceInfo.id;
            if (::DisplayConfigGetDeviceInfo(&sourceName.header) != ERROR_SUCCESS
                || sourceName.viewGdiDeviceName[0] == L'\0')
            {
                continue;
            }

            std::wstring normDev = NormalizeDevicePathKey(sourceName.viewGdiDeviceName);
            auto it = updateByDevice.find(normDev);
            if (it == updateByDevice.end())
            {
                continue;
            }

            auto srcIdx = GetPathSourceModeIdx(path, modes.size());
            if (!srcIdx.has_value())
            {
                continue;
            }
            auto& mode = modes[*srcIdx];
            if (mode.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
            {
                continue;
            }

            mode.sourceMode.position.x = static_cast<LONG>(it->second->osX);
            mode.sourceMode.position.y = static_cast<LONG>(it->second->osY);
            if (updatedSourceModeIndices.insert(*srcIdx).second)
            {
                ++matchedSources;
            }
        }

        if (matchedSources == 0)
        {
            return ApplyDisplayOrigins(updates);
        }

        EnsurePrimaryZeroOrigin(paths, modes);

        UINT32 const flags = SDC_APPLY
            | SDC_USE_SUPPLIED_DISPLAY_CONFIG
            | SDC_ALLOW_CHANGES
            | (saveToDatabase ? SDC_SAVE_TO_DATABASE : 0u);
        LONG const status = ::SetDisplayConfig(
            static_cast<UINT32>(paths.size()),
            paths.data(),
            static_cast<UINT32>(modes.size()),
            modes.data(),
            flags);
        if (status == ERROR_SUCCESS)
        {
            return true;
        }
        return ApplyDisplayOrigins(updates);
    }
} // namespace SystemDisplay

#else

namespace SystemDisplay
{
    std::vector<DisplayInfo> EnumerateActiveDisplays()
    {
        return {};
    }

    std::vector<InactiveAvailableDisplay> QueryInactiveAvailableDisplays(
        bool* outQuerySucceeded,
        int32_t* outLastStatus)
    {
        if (outQuerySucceeded) *outQuerySucceeded = true;
        if (outLastStatus) *outLastStatus = 0;
        return {};
    }

    std::optional<DisplayInfo> DisplayAtPoint(int /*screenX*/, int /*screenY*/)
    {
        return std::nullopt;
    }

    std::optional<DisplayInfo> DisplayAtCursor()
    {
        return std::nullopt;
    }

    bool ApplyDisplayOrigins(std::vector<DisplayOriginUpdate> const& /*updates*/)
    {
        return false;
    }

    bool ApplyDisplayOriginsCcd(std::vector<DisplayOriginUpdate> const& /*updates*/, bool /*saveToDatabase*/)
    {
        return false;
    }

    bool IsDisplayAdvancedColorEnabled(std::wstring const& /*gdiDeviceName*/) noexcept
    {
        return false;
    }

    GammaBlanker& GammaBlanker::Instance() noexcept
    {
        static GammaBlanker instance;
        return instance;
    }

    bool GammaBlanker::HasModifiedGammaAtomic() noexcept
    {
        return false;
    }

    void GammaBlanker::EmergencyRestoreAllAtomic() noexcept
    {
    }

    GammaBlanker::~GammaBlanker() = default;

    bool GammaBlanker::Blank(std::wstring const& /*gdiDeviceName*/)
    {
        return false;
    }

    bool GammaBlanker::SetBrightness(std::wstring const& /*gdiDeviceName*/, int /*brightnessPercent*/)
    {
        return false;
    }

    int GammaBlanker::CurrentBrightness(std::wstring const& /*gdiDeviceName*/) const
    {
        return 100;
    }

    bool GammaBlanker::Restore(std::wstring const& /*gdiDeviceName*/)
    {
        return false;
    }

    void GammaBlanker::RestoreAll()
    {
    }

    bool GammaBlanker::IsBlanked(std::wstring const& /*gdiDeviceName*/) const
    {
        return false;
    }

    bool GammaBlanker::IsModified(std::wstring const& /*gdiDeviceName*/) const
    {
        return false;
    }

    bool GammaBlanker::HasNonLinearBaseline(std::wstring const& /*gdiDeviceName*/) const
    {
        return false;
    }

    bool GammaBlanker::LastWriteFailed(std::wstring const& /*gdiDeviceName*/) const
    {
        return false;
    }

    CcdSoftDisconnectManager& CcdSoftDisconnectManager::Instance() noexcept
    {
        static CcdSoftDisconnectManager instance;
        return instance;
    }

    bool CcdSoftDisconnectManager::HasDisconnectedDisplaysAtomic() noexcept
    {
        return false;
    }

    CcdSoftDisconnectManager::~CcdSoftDisconnectManager() = default;

    TargetAvailabilityProbe CcdSoftDisconnectManager::ProbeTargetAvailability(std::wstring const& stableKey) const
    {
        if (Detail::TrimWide(stableKey).empty())
        {
            return TargetAvailabilityProbe{ TargetAvailabilityState::Unavailable, 87 };
        }
        return TargetAvailabilityProbe{ TargetAvailabilityState::Unavailable, 0 };
    }

    size_t CcdSoftDisconnectManager::TrackedCount() const noexcept
    {
        return 0;
    }

    bool CcdSoftDisconnectManager::IsTargetPhysicallyAvailable(std::wstring const& stableKey) const
    {
        return ProbeTargetAvailability(stableKey).state == TargetAvailabilityState::Available;
    }

    bool CcdSoftDisconnectManager::IsSoftDisconnected(std::wstring const& /*stableKey*/) const
    {
        return false;
    }

    bool CcdSoftDisconnectManager::SoftDisconnect(
        std::wstring const& /*stableKey*/,
        CcdOperationDiagnostics* outDiag)
    {
        if (outDiag)
        {
            *outDiag = CcdOperationDiagnostics{};
            outDiag->branch = "unsupported_platform";
            outDiag->targetActiveAfter = false;
        }
        return false;
    }

    bool CcdSoftDisconnectManager::SoftReconnect(
        std::wstring const& /*stableKey*/,
        CcdOperationDiagnostics* outDiag)
    {
        if (outDiag)
        {
            *outDiag = CcdOperationDiagnostics{};
            outDiag->branch = "unsupported_platform";
            outDiag->targetActiveAfter = false;
        }
        return false;
    }

    bool CcdSoftDisconnectManager::EnsureTargetActive(
        std::wstring const& /*stableKey*/,
        CcdOperationDiagnostics* outDiag)
    {
        if (outDiag)
        {
            *outDiag = CcdOperationDiagnostics{};
            outDiag->branch = "unsupported_platform";
            outDiag->targetActiveAfter = false;
        }
        return false;
    }

    void CcdSoftDisconnectManager::ForgetDisconnected(std::wstring const& /*stableKey*/) noexcept
    {
    }

    void CcdSoftDisconnectManager::RestoreAll() noexcept
    {
    }
} // namespace SystemDisplay

#endif
