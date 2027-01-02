#pragma once

// MiDisplay 方案 C 实屏物理校准 Direct2D 稀疏多表面浮层与便携几何/热区仲裁模块：
// 1. 每屏 4 条 76 DIP 穿透表面池（按 gdiDeviceName 键复用，Pass 1 45° 斜接梯形裁剪防拐角叠色，严禁整屏 4K DIB）：
//    哑光赤陶丝 (#A66B60 不可穿) + 冰川青光轨 (#2AA89A / #5EEAD4 可穿，含同机/跨机) +
//    Pass 2 四角 L 形折角标 + 物理世界单向对齐毫米标尺 + 建筑制图 T 形止点 + 熏黑曜石游标滑块手柄
// 2. 每屏池化 4 DIP 跨屏平行光学准线穿透细条（双衬底暗边 + 1.2 DIP 光学冰白丝）：收到物理毫米光标后仅调用
//    SetWindowPos(..., SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOREDRAW)，0 位图重绘、120/160Hz 零卡顿
// 3. 每屏至多一块局部聚光贴图，跟随物理准线并按接缝实际重叠段裁切。所有显隐与移动均在浮层线程执行。
// 4. 发起端顶部 Smoked Obsidian Liquid Glass 双色图例一体化「完成」轻浮层（仅 localHostId == initiatorHostId 显示），
//    距物理顶边 >= 84 DIP 且距工作区顶边 >= 24 DIP，暴露无锁 GetDonePillScreenRect() 与 HitTestDoneButtonScreenPx() 供钩子放行与 UIPI 兜底。

#include "PeerLayout.h"
#include "PeerProtocol.h"
#include "SystemDisplay.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>
#endif

namespace Calibration
{
    inline constexpr double kEdgeStripThicknessDip = 76.0;
    inline constexpr double kBlueHotzoneDip = 32.0;          // 全边核心轨热区深度（DIP）
    inline constexpr double kBlueHandleDepthDip = 64.0;      // 蓝段中点双向手柄胶囊热区深度（DIP）
    inline constexpr double kBlueHandleLengthDip = 104.0;    // 蓝段中点双向手柄胶囊热区切向长度（DIP）
    inline constexpr double kBlueHandleFullSeamMinDip = 96.0;// >= 96 DIP 全尺寸胶囊；[36, 96) 按 len/96 等比缩放
    inline constexpr double kBlueHandleVisibleMinDip = 36.0; // 非拖动时，短于 36 DIP 的接缝只绘制轨道
    inline constexpr double kGuideLineThicknessDip = 4.0;    // 跨屏平行光学准线厚度（双衬底暗边 + 1.2 DIP 冰白核心）
    inline constexpr double kDonePillTopMarginDip = 84.0;    // 顶部「完成」轻浮层距屏幕物理顶边最小距离（DIP）
    inline constexpr double kDonePillWorkAreaMinTopMarginDip = 24.0;
    inline constexpr double kDragBadgeEdgeInsetDip = 86.0;   // 拖动毫米读数胶囊距边内缩（DIP）

    // Only the visual shrinks with the overlap. Keep the captured handle
    // legible when the seam passes below its normal visibility threshold.
    inline double VernierHandleScale(double lengthDip, bool dragging) noexcept
    {
        if (!(lengthDip > 0.0) || (!dragging && lengthDip < kBlueHandleVisibleMinDip)) return 0.0;
        return std::clamp(lengthDip, kBlueHandleVisibleMinDip, kBlueHandleFullSeamMinDip)
            / kBlueHandleFullSeamMinDip;
    }

    struct ScreenRectPx
    {
        int left{ 0 };
        int top{ 0 };
        int right{ 0 };
        int bottom{ 0 };

        int Width() const noexcept { return right - left; }
        int Height() const noexcept { return bottom - top; }
        bool IsEmpty() const noexcept { return right <= left || bottom <= top; }

        bool Contains(int x, int y) const noexcept
        {
            return !IsEmpty() && x >= left && x < right && y >= top && y < bottom;
        }

        bool operator==(ScreenRectPx const&) const = default;
    };

    struct LocalDisplayCalibrationSurfaceSpec
    {
        std::wstring gdiDeviceName;   // 表面池主键（例如 L"\\\\.\\DISPLAY1"）
        std::string displayKey;       // 稳定键，匹配 PeerDisplayDescriptor::displayKey
        std::string hostId;
        ScreenRectPx boundsPx{};      // OS 虚拟桌面像素边界
        ScreenRectPx workAreaPx{};    // OS 工作区像素边界（定位顶部「完成」轻浮层避让任务栏）
        double dpiScale{ 1.0 };       // 显示器有效缩放因子 (dpi / 96.0)
        bool isPrimary{ false };
        PeerProtocol::PeerDisplayDescriptor descriptor{};
        PeerProtocol::UnifiedDisplayPlacement placement{};
        PeerLayout::DisplayBorderLayout border{};
    };

    struct OverlayScene
    {
        bool active{ false };
        bool isInitiator{ false };
        std::string localHostId;
        std::string initiatorHostId;
        std::wstring initiatorGdiDeviceName; // 优先放置顶部「完成」轻浮层的发起屏
        std::vector<LocalDisplayCalibrationSurfaceSpec> displays;
        std::vector<PeerLayout::WorkspaceSeamDescriptor> seams;
        bool hasVerticalBlueSeam{ false };
        bool hasHorizontalBlueSeam{ false };
        std::string hoveredSeamId;
        std::string draggingSeamId;
        double draggingDeltaMm{ 0.0 };
        // 与 seams 一一对应。缓存两侧物理边位置，避免热路径拷贝或查找完整布局。
        struct SeamEdgesMm { double anchor; double target; };
        std::vector<SeamEdgesMm> seamEdgesMm;

        void CacheSeamEdges(PeerProtocol::UnifiedWorkspaceLayout const& layout)
        {
            auto coordinate = [&](std::string const& host, std::string const& key, PeerLayout::AdjacencyEdge edge) {
                for (auto const& d : layout.displays)
                {
                    if (d.hostId != host || d.displayKey != key) continue;
                    switch (edge)
                    {
                    case PeerLayout::AdjacencyEdge::Left: return d.xMm;
                    case PeerLayout::AdjacencyEdge::Right: return d.RightMm();
                    case PeerLayout::AdjacencyEdge::Top: return d.yMm;
                    case PeerLayout::AdjacencyEdge::Bottom: return d.BottomMm();
                    }
                }
                return std::numeric_limits<double>::quiet_NaN();
            };
            seamEdgesMm.clear();
            seamEdgesMm.reserve(seams.size());
            for (auto const& s : seams)
                seamEdgesMm.push_back({ coordinate(s.anchorHostId, s.anchorDisplayKey, s.anchorEdge),
                                        coordinate(s.targetHostId, s.targetDisplayKey, s.targetEdge) });
        }
    };

    struct SeamSpotlight
    {
        PeerLayout::WorkspaceSeamDescriptor const* seam{ nullptr };
        double strength{ 0.0 };
    };

    // 双端使用同一物理坐标与同一段重叠范围。取离指针更近的一侧，消除边框间隙和混合 DPI 对亮度的影响。
    inline SeamSpotlight ResolveSeamSpotlight(OverlayScene const& scene, PeerLayout::Point2D cursorMm) noexcept
    {
        SeamSpotlight result{};
        if (!scene.active || !std::isfinite(cursorMm.x) || !std::isfinite(cursorMm.y)) return result;
        double nearest = 28.0;
        for (size_t i = 0; i < scene.seams.size() && i < scene.seamEdgesMm.size(); ++i)
        {
            auto const& s = scene.seams[i];
            auto const& edges = scene.seamEdgesMm[i];
            bool const vertical = s.axis == PeerLayout::WorkspaceSeamAxis::Vertical;
            double const t = vertical ? cursorMm.y : cursorMm.x;
            double const n = vertical ? cursorMm.x : cursorMm.y;
            if (t < s.overlapStartMm - 0.5 || t > s.overlapEndMm + 0.5) continue;
            if (!scene.draggingSeamId.empty())
            {
                if (scene.draggingSeamId == s.seamId) return { &s, 1.0 };
                continue;
            }
            double const d = (std::min)(std::abs(n - edges.anchor), std::abs(n - edges.target));
            if (!std::isfinite(d) || d > nearest || (d == nearest && scene.hoveredSeamId != s.seamId))
                continue;
            nearest = d;
            double const f = std::clamp((28.0 - d) / 20.0, 0.0, 1.0);
            result = { &s, f * f * (3.0 - 2.0 * f) };
        }
        return result;
    }

    struct BlueSeamHitResult
    {
        std::string seamId;
        std::string displayKey;
        ScreenRectPx boundsPx{};
        PeerLayout::AdjacencyEdge edge{ PeerLayout::AdjacencyEdge::Right };
        PeerLayout::WorkspaceSeamAxis axis{ PeerLayout::WorkspaceSeamAxis::Vertical };
        double mmPerPixel{ 0.25 };
        // 与 PeerLayout::ApplySeamTangentDelta 的 fixed/moving 方向对齐：
        // 拖动 fixed 侧屏时为 +1.0，拖动 moving 侧屏时为 -1.0，确保蓝带视觉上 1:1 跟随鼠标切向移动
        double tangentSign{ 1.0 };
        double currentOffsetMm{ 0.0 };
    };

    // =========================================================================
    // 便携纯算法辅助函数（macOS clang++ / Windows MSVC 零平台依赖，单测直接覆盖）
    // =========================================================================

    // 0x14 CalibrationStateSync 并发启动确定性 LWW 裁决：(tsMs, initiatorHostId) 严格更大者胜
    inline bool ShouldAcceptRemoteCalibrationStart(
        bool localActive,
        int64_t localTsMs,
        std::string_view localInitiatorHostId,
        int64_t remoteTsMs,
        std::string_view remoteInitiatorHostId) noexcept
    {
        if (!localActive)
        {
            return true;
        }
        if (remoteTsMs != localTsMs)
        {
            return remoteTsMs > localTsMs;
        }
        return remoteInitiatorHostId > localInitiatorHostId;
    }

    // 防 DDC 掉线快路径判定：活跃显示器集合（GDI 设备名 + 分辨率 + 旋转）完全未变，仅 bounds.left/top 原点平移
    inline bool IsOriginOnlyDisplayChange(
        std::vector<SystemDisplay::DisplayInfo> const& prev,
        std::vector<SystemDisplay::DisplayInfo> const& next) noexcept
    {
        if (prev.empty() || prev.size() != next.size())
        {
            return false;
        }
        bool anyOriginMoved = false;
        for (auto const& p : prev)
        {
            if (p.gdiDeviceName.empty())
            {
                return false;
            }
            SystemDisplay::DisplayInfo const* matched = nullptr;
            for (auto const& n : next)
            {
                if (n.gdiDeviceName == p.gdiDeviceName)
                {
                    matched = &n;
                    break;
                }
            }
            if (!matched)
            {
                return false;
            }
            if (matched->stableKey != p.stableKey
                || matched->bounds.Width() != p.bounds.Width()
                || matched->bounds.Height() != p.bounds.Height()
                || matched->pixelWidth != p.pixelWidth
                || matched->pixelHeight != p.pixelHeight
                || SystemDisplay::NormalizeRotation(matched->rotationDegrees)
                    != SystemDisplay::NormalizeRotation(p.rotationDegrees))
            {
                return false;
            }
            if (matched->bounds.left != p.bounds.left || matched->bounds.top != p.bounds.top)
            {
                anyOriginMoved = true;
            }
        }
        return anyOriginMoved;
    }

    // 计算拖动蓝边时传给 PeerLayout::ApplySeamTangentDelta 的切向符号（+1 固定侧，-1 移动侧）
    inline double ComputeSeamDragTangentSign(
        PeerProtocol::UnifiedWorkspaceLayout const& layout,
        PeerLayout::WorkspaceSeamDescriptor const& seam,
        std::string_view draggedHostId,
        std::string_view draggedDisplayKey,
        std::string_view anchorHostId) noexcept
    {
        PeerProtocol::UnifiedDisplayPlacement const* dispA = nullptr;
        PeerProtocol::UnifiedDisplayPlacement const* dispB = nullptr;
        for (auto const& d : layout.displays)
        {
            if (!dispA && d.hostId == seam.anchorHostId && d.displayKey == seam.anchorDisplayKey)
            {
                dispA = &d;
            }
            if (!dispB && d.hostId == seam.targetHostId && d.displayKey == seam.targetDisplayKey)
            {
                dispB = &d;
            }
        }
        if (!dispA || !dispB)
        {
            return 1.0;
        }

        bool const fixedIsA = PeerLayout::ResolveSeamFixedIsA(layout, seam, anchorHostId);
        auto const* fixedDisp = fixedIsA ? dispA : dispB;
        if (fixedDisp->hostId == draggedHostId && fixedDisp->displayKey == draggedDisplayKey)
        {
            return 1.0;
        }
        return -1.0;
    }

    // 复合蓝边抓取热区命中检测：
    // 1. 优先排除「完成」轻浮层矩形（100% 放行点击）；
    // 2. 命中条件为：全边核心轨 [0..32 DIP] ∪ 蓝段中点双向手柄胶囊 [0..64 DIP × 104 DIP]（短蓝缝 [36..96 DIP) 按 len/96 等比收窄手柄长度，<36 DIP 仅核心轨）。
    //    32..76 DIP 非手柄外围淡晕区绝不误拦截底层窗口点击。
    inline std::optional<BlueSeamHitResult> HitTestBlueSeamHotzone(
        OverlayScene const& scene,
        PeerProtocol::UnifiedWorkspaceLayout const& layout,
        int cursorX,
        int cursorY,
        ScreenRectPx const& donePillRect)
    {
        if (!scene.active)
        {
            return std::nullopt;
        }
        if (!donePillRect.IsEmpty() && donePillRect.Contains(cursorX, cursorY))
        {
            return std::nullopt;
        }

        LocalDisplayCalibrationSurfaceSpec const* hostDisp = nullptr;
        for (auto const& d : scene.displays)
        {
            if (d.boundsPx.Contains(cursorX, cursorY))
            {
                hostDisp = &d;
                break;
            }
        }
        if (!hostDisp)
        {
            // 容忍最右/最底 1px 边界吸附点
            for (auto const& d : scene.displays)
            {
                if (cursorX >= d.boundsPx.left && cursorX <= d.boundsPx.right
                    && cursorY >= d.boundsPx.top && cursorY <= d.boundsPx.bottom)
                {
                    hostDisp = &d;
                    break;
                }
            }
        }
        if (!hostDisp)
        {
            return std::nullopt;
        }

        int const clampedX = std::clamp(cursorX, hostDisp->boundsPx.left, (std::max)(hostDisp->boundsPx.left, hostDisp->boundsPx.right - 1));
        int const clampedY = std::clamp(cursorY, hostDisp->boundsPx.top, (std::max)(hostDisp->boundsPx.top, hostDisp->boundsPx.bottom - 1));
        double const scale = (hostDisp->dpiScale > 0.1) ? hostDisp->dpiScale : 1.0;
        int const coreRailPx = (std::max)(1, static_cast<int>(std::lround(kBlueHotzoneDip * scale)));
        int const handleDepthPx = (std::max)(coreRailPx, static_cast<int>(std::lround(kBlueHandleDepthDip * scale)));

        struct EdgeCandidate
        {
            PeerLayout::AdjacencyEdge edge;
            int distPx;
            double tangentPos;
        };
        std::array<EdgeCandidate, 4> const candidates = { {
            { PeerLayout::AdjacencyEdge::Left,   clampedX - hostDisp->boundsPx.left,          static_cast<double>(clampedY - hostDisp->boundsPx.top) },
            { PeerLayout::AdjacencyEdge::Right,  (hostDisp->boundsPx.right - 1) - clampedX,   static_cast<double>(clampedY - hostDisp->boundsPx.top) },
            { PeerLayout::AdjacencyEdge::Top,    clampedY - hostDisp->boundsPx.top,           static_cast<double>(clampedX - hostDisp->boundsPx.left) },
            { PeerLayout::AdjacencyEdge::Bottom, (hostDisp->boundsPx.bottom - 1) - clampedY,  static_cast<double>(clampedX - hostDisp->boundsPx.left) },
        } };

        std::optional<BlueSeamHitResult> bestHit;
        int bestDist = handleDepthPx + 1;

        for (auto const& c : candidates)
        {
            if (c.distPx < 0 || c.distPx > handleDepthPx || c.distPx >= bestDist)
            {
                continue;
            }
            auto const& segments = hostDisp->border.SegmentsFor(c.edge);
            for (auto const& seg : segments)
            {
                if (!seg.isBlueSeam || !seg.seamId.has_value() || seg.seamId->empty())
                {
                    continue;
                }
                bool const inTangentSpan = (c.tangentPos >= seg.startLogical - 1.0 && c.tangentPos <= seg.endLogical + 1.0);
                if (!inTangentSpan)
                {
                    continue;
                }
                bool const inCoreRail = (c.distPx <= coreRailPx);
                bool inHandleCapsule = false;
                if (!inCoreRail && c.distPx <= handleDepthPx)
                {
                    double const segLenDip = (seg.endLogical - seg.startLogical) / scale;
                    if (segLenDip >= kBlueHandleVisibleMinDip)
                    {
                        double const capScale = (segLenDip >= kBlueHandleFullSeamMinDip)
                            ? 1.0
                            : (segLenDip / kBlueHandleFullSeamMinDip);
                        double const halfHandlePx = 0.5 * (kBlueHandleLengthDip * capScale) * scale;
                        double const midTangent = 0.5 * (seg.startLogical + seg.endLogical);
                        if (std::fabs(c.tangentPos - midTangent) <= halfHandlePx)
                        {
                            inHandleCapsule = true;
                        }
                    }
                }
                if (inCoreRail || inHandleCapsule)
                {
                    PeerLayout::WorkspaceSeamDescriptor const* seamDesc = nullptr;
                    for (auto const& s : scene.seams)
                    {
                        if (s.seamId == *seg.seamId)
                        {
                            seamDesc = &s;
                            break;
                        }
                    }

                    bool const isVertical = (c.edge == PeerLayout::AdjacencyEdge::Left || c.edge == PeerLayout::AdjacencyEdge::Right);
                    double const spanPx = isVertical
                        ? static_cast<double>((std::max)(1, hostDisp->boundsPx.Height()))
                        : static_cast<double>((std::max)(1, hostDisp->boundsPx.Width()));
                    double const extentMm = isVertical
                        ? (hostDisp->placement.heightMm > 0.0 ? hostDisp->placement.heightMm : PeerLayout::SafeMmExtent(hostDisp->descriptor.orientedHeightMm, spanPx))
                        : (hostDisp->placement.widthMm > 0.0 ? hostDisp->placement.widthMm : PeerLayout::SafeMmExtent(hostDisp->descriptor.orientedWidthMm, spanPx));

                    BlueSeamHitResult hit{};
                    hit.seamId = *seg.seamId;
                    hit.displayKey = hostDisp->displayKey;
                    hit.boundsPx = hostDisp->boundsPx;
                    hit.edge = c.edge;
                    hit.axis = isVertical ? PeerLayout::WorkspaceSeamAxis::Vertical : PeerLayout::WorkspaceSeamAxis::Horizontal;
                    hit.mmPerPixel = extentMm / spanPx;
                    hit.currentOffsetMm = seamDesc ? seamDesc->offsetMm : 0.0;
                    hit.tangentSign = seamDesc
                        ? ComputeSeamDragTangentSign(layout, *seamDesc, hostDisp->hostId, hostDisp->displayKey, scene.initiatorHostId)
                        : 1.0;

                    bestDist = c.distPx;
                    bestHit = std::move(hit);
                    break;
                }
            }
        }
        return bestHit;
    }

    // 本机虚拟桌面像素坐标 -> 全局物理毫米坐标
    inline std::optional<PeerLayout::Point2D> ProjectLocalCursorToPhysicalMm(
        std::vector<LocalDisplayCalibrationSurfaceSpec> const& displays,
        int cursorX,
        int cursorY) noexcept
    {
        if (displays.empty())
        {
            return std::nullopt;
        }
        LocalDisplayCalibrationSurfaceSpec const* best = nullptr;
        double bestDistSq = 1e30;
        for (auto const& d : displays)
        {
            if (d.boundsPx.Contains(cursorX, cursorY))
            {
                best = &d;
                break;
            }
            int cx = std::clamp(cursorX, d.boundsPx.left, (std::max)(d.boundsPx.left, d.boundsPx.right - 1));
            int cy = std::clamp(cursorY, d.boundsPx.top, (std::max)(d.boundsPx.top, d.boundsPx.bottom - 1));
            double dx = static_cast<double>(cursorX - cx);
            double dy = static_cast<double>(cursorY - cy);
            double distSq = dx * dx + dy * dy;
            if (distSq < bestDistSq)
            {
                bestDistSq = distSq;
                best = &d;
            }
        }
        if (!best)
        {
            return std::nullopt;
        }
        return PeerLayout::LogicalPointToPhysicalMm(
            best->descriptor,
            best->placement,
            PeerLayout::Point2D{ static_cast<double>(cursorX), static_cast<double>(cursorY) });
    }

    // 计算某块屏上水平/竖直辅助线（3 DIP）的目标屏幕像素坐标；若物理坐标不在该屏物理范围内返回 nullopt
    inline std::optional<int> ComputeGuideLinePositionPx(
        LocalDisplayCalibrationSurfaceSpec const& disp,
        PeerLayout::Point2D const& cursorMm,
        int guideThicknessPx,
        PeerLayout::WorkspaceSeamAxis seamAxis) noexcept
    {
        double const tolMm = 0.5;
        if (seamAxis == PeerLayout::WorkspaceSeamAxis::Vertical)
        {
            // 有竖向蓝缝 -> 显示水平横线（沿 Y 定位）
            if (cursorMm.y < disp.placement.yMm - tolMm || cursorMm.y > disp.placement.BottomMm() + tolMm)
            {
                return std::nullopt;
            }
            auto pt = PeerLayout::PhysicalMmToLogicalPoint(disp.descriptor, disp.placement, cursorMm);
            int y = static_cast<int>(std::lround(pt.y)) - guideThicknessPx / 2;
            int maxY = (std::max)(disp.boundsPx.top, disp.boundsPx.bottom - guideThicknessPx);
            return std::clamp(y, disp.boundsPx.top, maxY);
        }
        else
        {
            // 有横向蓝缝 -> 显示竖直纵线（沿 X 定位）
            if (cursorMm.x < disp.placement.xMm - tolMm || cursorMm.x > disp.placement.RightMm() + tolMm)
            {
                return std::nullopt;
            }
            auto pt = PeerLayout::PhysicalMmToLogicalPoint(disp.descriptor, disp.placement, cursorMm);
            int x = static_cast<int>(std::lround(pt.x)) - guideThicknessPx / 2;
            int maxX = (std::max)(disp.boundsPx.left, disp.boundsPx.right - guideThicknessPx);
            return std::clamp(x, disp.boundsPx.left, maxX);
        }
    }

    struct SpotlightPlacement
    {
        PeerLayout::AdjacencyEdge edge{};
        int x{}, y{};
        int width{}, height{};
        ScreenRectPx source{};
    };

    // 亮芯以准线的像素中心为基准。靠近重叠段端点时只裁剪位图，不挪动中心或覆盖相邻接缝。
    inline std::optional<SpotlightPlacement> ComputeSpotlightPlacement(
        LocalDisplayCalibrationSurfaceSpec const& disp, PeerLayout::WorkspaceSeamDescriptor const& seam,
        int guideCenterPx, bool narrow) noexcept
    {
        bool const anchor = disp.hostId == seam.anchorHostId && disp.displayKey == seam.anchorDisplayKey;
        if (!anchor && (disp.hostId != seam.targetHostId || disp.displayKey != seam.targetDisplayKey))
            return std::nullopt;
        auto const edge = anchor ? seam.anchorEdge : seam.targetEdge;
        auto const& b = disp.boundsPx;
        bool const vertical = seam.axis == PeerLayout::WorkspaceSeamAxis::Vertical;
        int const extent = vertical ? b.Height() : b.Width();
        int const center = guideCenterPx - (vertical ? b.top : b.left);
        if (b.IsEmpty() || center < 0 || center >= extent) return std::nullopt;
        for (auto const& seg : disp.border.SegmentsFor(edge))
        {
            if (!seg.isBlueSeam || !seg.seamId || *seg.seamId != seam.seamId) continue;
            int const lo = std::clamp(static_cast<int>(std::lround(seg.startLogical)), 0, extent);
            int const hi = std::clamp(static_cast<int>(std::lround(seg.endLogical)), 0, extent);
            if (hi <= lo) continue;
            double const spanMm = vertical ? disp.placement.heightMm : disp.placement.widthMm;
            int const tolerance = static_cast<int>(std::ceil(0.5 * extent / (std::max)(1.0, spanMm)));
            if (center < lo - tolerance || center > hi + tolerance) continue;
            double const scale = disp.dpiScale > 0.1 ? disp.dpiScale : 1.0;
            int const depth = (std::min)(static_cast<int>(std::lround((narrow ? 47 : 76) * scale)),
                                         vertical ? b.Width() : b.Height());
            int const half = static_cast<int>(std::lround((narrow ? 45 : 92) * scale));
            int const start = center - half;
            int const from = (std::max)(0, lo - start);
            int const to = (std::min)(half * 2, hi - start);
            if (to <= from) continue;
            if (vertical)
            {
                int const x = edge == PeerLayout::AdjacencyEdge::Left ? b.left : b.right - depth;
                return SpotlightPlacement{ edge, x, b.top + start + from, depth, half * 2, { 0, from, depth, to } };
            }
            int const y = edge == PeerLayout::AdjacencyEdge::Top ? b.top : b.bottom - depth;
            return SpotlightPlacement{ edge, b.left + start + from, y, half * 2, depth, { from, 0, to, depth } };
        }
        return std::nullopt;
    }

    // 格式化拖动时的毫米偏移读数（例如 "+18 mm" / "-12 mm" / "0 mm"）
    inline std::wstring FormatDeltaMmBadgeText(double deltaMm)
    {
        long long rounded = std::isfinite(deltaMm) ? std::llround(deltaMm) : 0LL;
        if (rounded > 0)
        {
            return L"+" + std::to_wstring(rounded) + L" mm";
        }
        if (rounded < 0)
        {
            return L"-" + std::to_wstring(-rounded) + L" mm";
        }
        return L"0 mm";
    }

    // =========================================================================
    // Win32 Direct2D 独立 UI 线程多表面浮层控制器（托盘主进程专用）
    // =========================================================================
    class ScreenCalibrationOverlay
    {
    public:
        ScreenCalibrationOverlay();
        ~ScreenCalibrationOverlay();

        ScreenCalibrationOverlay(ScreenCalibrationOverlay const&) = delete;
        ScreenCalibrationOverlay& operator=(ScreenCalibrationOverlay const&) = delete;

        // 发起端顶部「完成」轻浮层点击回调（从浮层 UI 线程回调，调用方应 Post 回托盘线程）
        void SetOnFinishClicked(std::function<void()> callback);

        // 线程安全：更新或展示校准浮层场景（红/蓝边带 + 辅助线池 + 发起端顶部「完成」轻浮层）
        void UpdateScene(OverlayScene scene);

        // 线程安全（120/160Hz 热路径）：仅移动辅助线细条（SetWindowPos SWP_NOREDRAW，0 位图重绘）
        void UpdateCursorMm(double xMm, double yMm, bool visible, bool dragging);

        // 线程安全：立即隐藏所有校准浮层窗口（不销毁线程，下次秒开）
        void Hide();

        // 线程安全：完全停止浮层 UI 线程并销毁全部 HWND / DIB / D2D 资源（退出时调用）
        void Stop();

        // 零锁原子读取：获取发起端顶部「完成」轻浮层的物理屏幕 RECT（供 MouseHookProc 优先 100% 放行点击）
        ScreenRectPx GetDonePillScreenRect() const noexcept;

        // 零锁原子检测：判断屏幕物理像素坐标是否命中顶部「完成」按钮（供 SoftKvmEngine UIPI 高权前台点击兜底）
        bool HitTestDoneButtonScreenPx(int x, int y) const noexcept;

    private:
#ifdef _WIN32
        struct LayeredSurface
        {
            HWND hwnd{ nullptr };
            HDC memDc{ nullptr };
            HBITMAP dib{ nullptr };
            HGDIOBJ oldBmp{ nullptr };
            void* bits{ nullptr };
            int width{ 0 };
            int height{ 0 };
            int lastX{ 0 };
            int lastY{ 0 };
            bool visible{ false };
            bool bitmapUploaded{ false };
        };

        struct EdgeStripRenderSnapshot
        {
            bool valid{ false };
            ScreenRectPx boundsPx{};
            double dpiScale{ 0.0 };
            std::vector<PeerLayout::DisplayEdgeSegment> segments;
            std::string hoveredSeamId;
            std::string draggingSeamId;
            double worldOriginMm{ 0.0 };
            double mmPerDip{ 0.0 };

            bool Matches(EdgeStripRenderSnapshot const& other) const noexcept
            {
                return valid && other.valid
                    && boundsPx == other.boundsPx
                    && std::fabs(dpiScale - other.dpiScale) <= 1e-4
                    && segments == other.segments
                    && hoveredSeamId == other.hoveredSeamId
                    && draggingSeamId == other.draggingSeamId
                    && std::fabs(worldOriginMm - other.worldOriginMm) <= 1e-4
                    && std::fabs(mmPerDip - other.mmPerDip) <= 1e-6;
            }
        };

        struct DonePillRenderSnapshot
        {
            bool valid{ false };
            bool showDonePill{ false };
            ScreenRectPx donePillRect{};
            bool doneHovered{ false };
            bool donePressed{ false };
            double dpiScale{ 0.0 };

            bool Matches(DonePillRenderSnapshot const& other) const noexcept
            {
                return valid && other.valid
                    && showDonePill == other.showDonePill
                    && donePillRect == other.donePillRect
                    && doneHovered == other.doneHovered
                    && donePressed == other.donePressed
                    && std::fabs(dpiScale - other.dpiScale) <= 1e-4;
            }
        };

        struct SpotlightSurface
        {
            LayeredSurface sprite{};
            PeerLayout::AdjacencyEdge edge{};
            bool narrow{ false };
            ScreenRectPx source{};
            uint8_t alpha{ 0 };
        };

        struct DisplaySurfacePool
        {
            std::array<LayeredSurface, 4> edges{}; // 0=Left, 1=Right, 2=Top, 3=Bottom
            std::array<EdgeStripRenderSnapshot, 4> edgeSnapshots{};
            LayeredSurface horizGuide{};
            LayeredSurface vertGuide{};
            SpotlightSurface spotlight{};
            int lastGuideW{ 0 };
            int lastGuideH{ 0 };
            int lastGuideThicknessPx{ 0 };
            double lastScale{ 0.0 };
            bool lastGuideEmphasized{ false };
        };

        static LRESULT CALLBACK CommandWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
        static LRESULT CALLBACK PassiveWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
        static LRESULT CALLBACK DonePillWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

        bool EnsureThreadStarted();
        void UiThreadLoop();

        bool EnsureGraphicsResources();
        void ReleaseAllSurfacesOnUiThread();

        bool EnsureSurfaceWindow(LayeredSurface& surface, wchar_t const* className, bool interactive, void* userData);
        bool EnsureSurfaceBitmap(LayeredSurface& surface, int pixelWidth, int pixelHeight);
        void ReleaseSurfaceBitmap(LayeredSurface& surface);
        void DestroySurface(LayeredSurface& surface);
        bool PresentSurface(LayeredSurface& surface, int x, int y, uint8_t alpha = 255, ScreenRectPx source = {});
        void MoveGuideSurfaceFast(LayeredSurface& surface, int x, int y);
        void HideSurface(LayeredSurface& surface);

        void ApplySceneOnUiThread(OverlayScene const& scene);
        void HideAllOnUiThread();
        void ApplyCursorGuidesOnUiThread(bool refreshRulers = false);
        void ShowSpotlight(SpotlightSurface& spot, LocalDisplayCalibrationSurfaceSpec const& disp,
            SeamSpotlight focus, int guideCenterPx, bool narrow);

        void RenderEdgeStripOnUiThread(
            LayeredSurface& surface,
            EdgeStripRenderSnapshot& snapshot,
            LocalDisplayCalibrationSurfaceSpec const& disp,
            PeerLayout::AdjacencyEdge edge,
            OverlayScene const& scene);
        void EnsureGuideBitmapsOnUiThread(
            DisplaySurfacePool& pool,
            LocalDisplayCalibrationSurfaceSpec const& disp);
        void RenderGuideBitmapOnUiThread(LayeredSurface& surface, int pixelW, int pixelH, bool horizontal, double scale, bool emphasized);
        void RenderDonePillOnUiThread(OverlayScene const& scene);
        void RenderDragBadgeOnUiThread(OverlayScene const& scene);

        LRESULT HandleDonePillMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
        bool HitTestDonePillBody(int clientX, int clientY) const noexcept;
        bool HitTestDoneButton(int clientX, int clientY) const noexcept;
        void PublishDonePillRects(ScreenRectPx const& pillRect, ScreenRectPx const& btnRect) noexcept;
        ScreenRectPx GetDoneButtonScreenRect() const noexcept;

        mutable std::mutex m_mutex;
        std::condition_variable m_readyCv;
        bool m_threadReady{ false };
        bool m_threadStartFailed{ false };
        bool m_stopped{ false };
        std::thread m_uiThread;
        HWND m_cmdHwnd{ nullptr };
        std::atomic<HWND> m_atomicCmdHwnd{ nullptr };

        OverlayScene m_pendingScene{};
        bool m_sceneDirty{ false };
        std::function<void()> m_onFinishClicked;

        // 120/160Hz 光标辅助线原子通道
        mutable std::mutex m_cursorMutex;
        double m_cursorXMm{ 0.0 };
        double m_cursorYMm{ 0.0 };
        bool m_cursorVisible{ false };
        bool m_cursorDragging{ false };
        std::atomic<bool> m_guidePostPending{ false };

        // 零锁 Seqlock Done Pill & Done Button 物理屏幕矩形镜像（防 torn / ABA 读）
        std::atomic<uint64_t> m_donePillSeq{ 0 };
        std::atomic<bool> m_donePillVisibleAtomic{ false };
        std::atomic<int> m_donePillLeftAtomic{ 0 };
        std::atomic<int> m_donePillTopAtomic{ 0 };
        std::atomic<int> m_donePillRightAtomic{ 0 };
        std::atomic<int> m_donePillBottomAtomic{ 0 };
        std::atomic<int> m_doneBtnLeftAtomic{ 0 };
        std::atomic<int> m_doneBtnTopAtomic{ 0 };
        std::atomic<int> m_doneBtnRightAtomic{ 0 };
        std::atomic<int> m_doneBtnBottomAtomic{ 0 };

        // 仅在浮层 UI 线程访问的 Direct2D/DirectWrite 与表面池
        Microsoft::WRL::ComPtr<ID2D1Factory> m_d2dFactory;
        Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> m_dcTarget;
        Microsoft::WRL::ComPtr<IDWriteFactory> m_dwriteFactory;

        OverlayScene m_activeScene{};
        std::string m_spotlightDragId;
        ULONGLONG m_spotlightReleasedAt{ 0 };
        PeerLayout::Point2D m_releaseCursorMm{};
        std::unordered_map<std::wstring, DisplaySurfacePool> m_screenPool;
        LayeredSurface m_donePill{};
        DonePillRenderSnapshot m_donePillSnapshot{};
        LayeredSurface m_dragBadge{};
        double m_donePillScale{ 1.0 };
        D2D1_RECT_F m_donePillBodyDip{};
        D2D1_RECT_F m_doneButtonDip{};
        bool m_doneHover{ false };
        bool m_donePressed{ false };
        bool m_doneTrackingMouse{ false };
#else
        mutable std::mutex m_mutex;
        OverlayScene m_pendingScene{};
        std::function<void()> m_onFinishClicked;
        std::atomic<bool> m_donePillVisibleAtomic{ false };
        std::atomic<int> m_donePillLeftAtomic{ 0 };
        std::atomic<int> m_donePillTopAtomic{ 0 };
        std::atomic<int> m_donePillRightAtomic{ 0 };
        std::atomic<int> m_donePillBottomAtomic{ 0 };
#endif
    };
} // namespace Calibration
