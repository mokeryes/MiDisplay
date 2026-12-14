#pragma once

#include <algorithm>
#include <optional>

namespace PanelPlacement
{
    struct Rect
    {
        int left;
        int top;
        int right;
        int bottom;
    };

    struct Position
    {
        int x;
        int y;
    };

    struct Anchor
    {
        Rect workArea;
        bool alignRight;
        bool alignBottom;
        // 可选点击点 / 托盘图标中心（仅 PlaceMenu / PlaceNearPoint 使用；主面板 Place 忽略，保持旧行为）
        std::optional<Position> point{};
    };

    // 以任务栏所在边缘为锚点，隐藏图标抽屉的坐标不参与定位。
    inline Anchor FromMonitor(Rect monitor, Rect workArea)
    {
        bool taskbarOnLeft = workArea.left > monitor.left;
        bool taskbarOnTop = workArea.top > monitor.top;
        return { workArea, !taskbarOnLeft, !taskbarOnTop };
    }

    inline Position Place(Anchor anchor, int width, int height, int margin)
    {
        auto work = anchor.workArea;
        int maxX = std::max(work.left, work.right - width);
        int maxY = std::max(work.top, work.bottom - height);
        int x = anchor.alignRight ? work.right - width - margin : work.left + margin;
        int y = anchor.alignBottom ? work.bottom - height - margin : work.top + margin;
        return { std::clamp(x, work.left, maxX), std::clamp(y, work.top, maxY) };
    }

    // 右键菜单定位：水平以 cursorX 居中，垂直紧贴点击点（点位于工作区下半区则菜单在其上方，否则在其下方），
    // 并严格 clamp 在 [left + margin, right - width - margin] x [top + margin, bottom - height - margin] 内
    // （工作区过小放不下时退化为贴 left / top）。
    inline Position PlaceNearPoint(Rect workArea, int cursorX, int cursorY, int width, int height, int margin)
    {
        int minX = workArea.left + margin;
        int minY = workArea.top + margin;
        int maxX = std::max(minX, workArea.right - width - margin);
        int maxY = std::max(minY, workArea.bottom - height - margin);
        int x = cursorX - width / 2;
        bool lowerHalf = cursorY >= workArea.top + (workArea.bottom - workArea.top) / 2;
        int y = lowerHalf ? cursorY - height - margin : cursorY + margin;
        return { std::clamp(x, minX, maxX), std::clamp(y, minY, maxY) };
    }

    // 有锚点坐标时跟随锚点，否则回退到任务栏边缘贴靠（与 Place 一致）
    inline Position PlaceMenu(Anchor anchor, int width, int height, int margin)
    {
        if (anchor.point)
        {
            return PlaceNearPoint(anchor.workArea, anchor.point->x, anchor.point->y, width, height, margin);
        }
        return Place(anchor, width, height, margin);
    }
}
