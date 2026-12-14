#include "../PanelPlacement.h"
#include <cstdio>

using namespace PanelPlacement;

int main()
{
    struct Case
    {
        char const* name;
        Rect monitor;
        Rect work;
        int width, height, margin;
        int x, y;
    };
    Case cases[] = {
        { "bottom taskbar", { 0, 0, 1920, 1080 }, { 0, 0, 1920, 1040 }, 360, 520, 8, 1552, 512 },
        { "top taskbar", { 0, 0, 1920, 1080 }, { 0, 40, 1920, 1080 }, 360, 520, 8, 1552, 48 },
        { "left taskbar", { 0, 0, 1920, 1080 }, { 48, 0, 1920, 1080 }, 360, 520, 8, 56, 552 },
        { "right taskbar", { 0, 0, 1920, 1080 }, { 0, 0, 1872, 1080 }, 360, 520, 8, 1504, 552 },
        { "negative monitor coordinates", { -1920, -100, 0, 980 }, { -1920, -100, 0, 940 }, 360, 520, 8, -368, 412 },
        { "small work area", { 0, 0, 200, 200 }, { 0, 0, 200, 150 }, 360, 520, 8, 0, 0 },
        { "scaled panel", { 0, 0, 3840, 2160 }, { 0, 0, 3840, 2048 }, 540, 780, 12, 3288, 1256 },
    };
    for (auto test : cases)
    {
        auto position = Place(FromMonitor(test.monitor, test.work), test.width, test.height, test.margin);
        if (position.x != test.x || position.y != test.y)
        {
            std::fprintf(stderr, "%s: got (%d,%d), expected (%d,%d)\n", test.name, position.x, position.y, test.x, test.y);
            return 1;
        }
    }

    // 右键菜单 PlaceNearPoint：X 跟随点击点并 clamp 到工作区
    struct NearCase
    {
        char const* name;
        Rect work;
        int cx, cy, width, height, margin;
        int x, y;
    };
    NearCase nearCases[] = {
        // 托盘图标在任务栏（工作区下方）-> 水平居中于图标，垂直贴工作区底部
        { "near: bottom tray icon centered", { 0, 0, 1920, 1040 }, 1700, 1060, 360, 520, 8, 1520, 512 },
        { "near: icon left of center follows X", { 0, 0, 1920, 1040 }, 600, 1060, 360, 520, 8, 420, 512 },
        { "near: clamp right edge", { 0, 0, 1920, 1040 }, 1910, 1060, 360, 520, 8, 1552, 512 },
        { "near: clamp left edge", { 0, 0, 1920, 1040 }, 5, 1060, 360, 520, 8, 8, 512 },
        { "near: cursor inside lower half opens above", { 0, 0, 1920, 1040 }, 900, 800, 360, 520, 8, 720, 272 },
        { "near: top taskbar opens below", { 0, 40, 1920, 1080 }, 1000, 20, 360, 520, 8, 820, 48 },
        { "near: negative monitor", { -1920, -100, 0, 940 }, -500, 960, 360, 520, 8, -680, 412 },
        { "near: small work area degrades to top-left", { 0, 0, 200, 150 }, 100, 160, 360, 520, 8, 8, 8 },
    };
    for (auto test : nearCases)
    {
        auto position = PlaceNearPoint(test.work, test.cx, test.cy, test.width, test.height, test.margin);
        if (position.x != test.x || position.y != test.y)
        {
            std::fprintf(stderr, "%s: got (%d,%d), expected (%d,%d)\n", test.name, position.x, position.y, test.x, test.y);
            return 1;
        }
    }

    // PlaceMenu：无锚点点位时与 Place 完全一致；有锚点点位时使用 PlaceNearPoint
    {
        Anchor plain = FromMonitor({ 0, 0, 1920, 1080 }, { 0, 0, 1920, 1040 });
        auto a = PlaceMenu(plain, 360, 520, 8);
        auto b = Place(plain, 360, 520, 8);
        if (a.x != b.x || a.y != b.y)
        {
            std::fprintf(stderr, "PlaceMenu without point must equal Place\n");
            return 1;
        }
        Anchor withPoint = plain;
        withPoint.point = Position{ 900, 1060 };
        auto c = PlaceMenu(withPoint, 360, 520, 8);
        if (c.x != 720 || c.y != 512)
        {
            std::fprintf(stderr, "PlaceMenu with point: got (%d,%d), expected (720,512)\n", c.x, c.y);
            return 1;
        }
        auto d = Place(withPoint, 360, 520, 8);
        if (d.x != b.x || d.y != b.y)
        {
            std::fprintf(stderr, "Place must ignore the anchor point\n");
            return 1;
        }
    }
    std::puts("Panel placement: 7 base cases + 8 near-point cases + PlaceMenu passed");
}
