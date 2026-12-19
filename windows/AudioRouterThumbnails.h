#pragma once

#include <cmath>
#include <string>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>

#include "TrayProtocol.h"
#include "UiTheme.h"

// WinUI 3 纯代码矢量图形工厂（通过显式类型别名隔离 wingdi.h 宏与全局函数）：
// 1. 场景磁带主图（310x160 矢量磁带，含双卷轴 RotateTransform 供托盘可见时驱动旋转）
// 2. 监听转盘 71 道精密单色刻度环（168x168）
// 3. 设置页「托盘视图」3 套方案迷你矢量缩略图（180x94）
namespace AudioRouterThumbnails
{
    using XamlRectangle = winrt::Microsoft::UI::Xaml::Shapes::Rectangle;
    using XamlEllipse = winrt::Microsoft::UI::Xaml::Shapes::Ellipse;
    using XamlLine = winrt::Microsoft::UI::Xaml::Shapes::Line;
    using XamlPath = winrt::Microsoft::UI::Xaml::Shapes::Path;
    using XamlPolygon = winrt::Microsoft::UI::Xaml::Shapes::Polygon;

    struct CassetteVisual
    {
        winrt::Microsoft::UI::Xaml::Controls::Viewbox root{ nullptr };
        winrt::Microsoft::UI::Xaml::Media::RotateTransform leftReel{ nullptr };
        winrt::Microsoft::UI::Xaml::Media::RotateTransform rightReel{ nullptr };
    };

    namespace Detail
    {
        inline constexpr double kPi = 3.14159265358979323846;

        inline winrt::Windows::UI::Color SurfaceSolidColor(UiPalette const& p) noexcept
        {
            return p.IsDark ? Ui::Rgb(0x20, 0x21, 0x27) : Ui::Rgb(0xFF, 0xFF, 0xFF);
        }

        inline winrt::Windows::UI::Color SteelColor(UiPalette const& p) noexcept
        {
            return p.IsDark ? Ui::Rgb(0x4B, 0x4D, 0x57) : Ui::Rgb(0xD0, 0xD2, 0xD9);
        }

        inline winrt::Windows::UI::Color VolumeFillColor(UiPalette const& p) noexcept
        {
            return p.IsDark
                ? Ui::WithAlpha(Ui::Rgb(0xF4, 0xF4, 0xF7), 0.145)
                : Ui::WithAlpha(Ui::Rgb(0x11, 0x11, 0x14), 0.105);
        }

        inline winrt::Windows::UI::Color HairStrongColor(UiPalette const& p) noexcept
        {
            return p.IsDark
                ? Ui::WithAlpha(Ui::Rgb(0xFF, 0xFF, 0xFF), 0.16)
                : Ui::WithAlpha(Ui::Rgb(0x11, 0x11, 0x14), 0.14);
        }

        inline XamlRectangle MakeRect(
            double x,
            double y,
            double w,
            double h,
            double rx,
            winrt::Windows::UI::Color fill,
            double strokeThickness = 0.0,
            winrt::Windows::UI::Color stroke = Ui::Rgba(0, 0, 0, 0))
        {
            XamlRectangle r;
            r.Width(w);
            r.Height(h);
            r.RadiusX(rx);
            r.RadiusY(rx);
            r.Fill(Ui::Brush(fill));
            if (strokeThickness > 0.0)
            {
                r.StrokeThickness(strokeThickness);
                r.Stroke(Ui::Brush(stroke));
            }
            r.IsHitTestVisible(false);
            winrt::Microsoft::UI::Xaml::Controls::Canvas::SetLeft(r, x);
            winrt::Microsoft::UI::Xaml::Controls::Canvas::SetTop(r, y);
            return r;
        }

        inline XamlEllipse MakeCircle(
            double cx,
            double cy,
            double radius,
            winrt::Windows::UI::Color fill,
            double strokeThickness = 0.0,
            winrt::Windows::UI::Color stroke = Ui::Rgba(0, 0, 0, 0))
        {
            XamlEllipse e;
            e.Width(radius * 2.0);
            e.Height(radius * 2.0);
            e.Fill(Ui::Brush(fill));
            if (strokeThickness > 0.0)
            {
                e.StrokeThickness(strokeThickness);
                e.Stroke(Ui::Brush(stroke));
            }
            e.IsHitTestVisible(false);
            winrt::Microsoft::UI::Xaml::Controls::Canvas::SetLeft(e, cx - radius);
            winrt::Microsoft::UI::Xaml::Controls::Canvas::SetTop(e, cy - radius);
            return e;
        }

        inline XamlLine MakeLine(
            double x1,
            double y1,
            double x2,
            double y2,
            winrt::Windows::UI::Color stroke,
            double strokeThickness,
            bool roundCap = false)
        {
            XamlLine l;
            l.X1(x1);
            l.Y1(y1);
            l.X2(x2);
            l.Y2(y2);
            l.Stroke(Ui::Brush(stroke));
            l.StrokeThickness(strokeThickness);
            if (roundCap)
            {
                l.StrokeStartLineCap(winrt::Microsoft::UI::Xaml::Media::PenLineCap::Round);
                l.StrokeEndLineCap(winrt::Microsoft::UI::Xaml::Media::PenLineCap::Round);
            }
            l.IsHitTestVisible(false);
            return l;
        }

        inline void AppendScrew(
            winrt::Microsoft::UI::Xaml::Controls::Canvas const& canvas,
            double cx,
            double cy)
        {
            canvas.Children().Append(MakeCircle(cx, cy, 3.2, Ui::Rgb(0x52, 0x53, 0x59)));
            auto const groove = Ui::Rgb(0xA8, 0xA9, 0xB0);
            canvas.Children().Append(MakeLine(cx - 1.5, cy - 1.5, cx + 1.5, cy + 1.5, groove, 1.0, true));
            canvas.Children().Append(MakeLine(cx - 1.5, cy + 1.5, cx + 1.5, cy - 1.5, groove, 1.0, true));
        }

        inline winrt::Microsoft::UI::Xaml::Media::RotateTransform AppendSpindle(
            winrt::Microsoft::UI::Xaml::Controls::Canvas const& canvas,
            double cx,
            double cy)
        {
            using winrt::Microsoft::UI::Xaml::Controls::Canvas;
            using winrt::Microsoft::UI::Xaml::Media::RotateTransform;

            canvas.Children().Append(MakeCircle(cx, cy, 22.0, Ui::Rgb(0x52, 0x53, 0x59), 1.0, Ui::Rgb(0x8F, 0x90, 0x97)));
            canvas.Children().Append(MakeCircle(cx, cy, 19.0, Ui::Rgb(0xEF, 0xEF, 0xF1)));

            Canvas reel;
            reel.Width(36.0);
            reel.Height(36.0);
            reel.IsHitTestVisible(false);
            Canvas::SetLeft(reel, cx - 18.0);
            Canvas::SetTop(reel, cy - 18.0);

            RotateTransform rot;
            rot.CenterX(18.0);
            rot.CenterY(18.0);
            rot.Angle(0.0);
            reel.RenderTransform(rot);

            reel.Children().Append(MakeCircle(18.0, 18.0, 13.0, Ui::Rgb(0x25, 0x26, 0x2C)));
            auto const spokeColor = Ui::Rgb(0xEF, 0xEF, 0xF1);
            for (int j = 0; j < 6; ++j)
            {
                double const rad = (static_cast<double>(j) * 60.0 - 90.0) * (kPi / 180.0);
                double const cosA = std::cos(rad);
                double const sinA = std::sin(rad);
                reel.Children().Append(MakeLine(
                    18.0 + 8.0 * cosA,
                    18.0 + 8.0 * sinA,
                    18.0 + 15.0 * cosA,
                    18.0 + 15.0 * sinA,
                    spokeColor,
                    3.6,
                    false));
            }

            canvas.Children().Append(reel);
            return rot;
        }
    } // namespace Detail

    // 视图 1「场景磁带」主矢量图（310x160，严格对齐 mockup renderCassetteSvg）
    inline CassetteVisual BuildCassetteCanvas(int activeOutputCount, UiPalette const& /*palette*/)
    {
        using winrt::Microsoft::UI::Xaml::Controls::Canvas;
        using winrt::Microsoft::UI::Xaml::Controls::TextBlock;
        using winrt::Microsoft::UI::Xaml::Controls::Viewbox;
        using winrt::Microsoft::UI::Xaml::Media::RectangleGeometry;
        using winrt::Microsoft::UI::Xaml::Media::Stretch;
        using winrt::Microsoft::UI::Xaml::TextAlignment;
        using winrt::Windows::UI::Text::FontWeights;

        CassetteVisual vis{};

        Canvas canvas;
        canvas.Width(310.0);
        canvas.Height(160.0);
        canvas.IsHitTestVisible(false);

        // 曜石外壳与内框
        canvas.Children().Append(Detail::MakeRect(2.0, 2.0, 306.0, 156.0, 16.0, Ui::Rgb(0x18, 0x19, 0x1D)));
        canvas.Children().Append(Detail::MakeRect(
            4.0, 3.0, 302.0, 151.0, 14.0,
            Ui::Rgb(0x2E, 0x2F, 0x36), 1.0, Ui::Rgb(0x55, 0x56, 0x5E)));

        // 米白贴纸与三条装饰横带
        canvas.Children().Append(Detail::MakeRect(19.0, 13.0, 272.0, 109.0, 10.0, Ui::Rgb(0xF2, 0xF1, 0xED)));
        auto const stripeColor = Ui::Rgb(0xB2, 0xB3, 0xB9);
        canvas.Children().Append(Detail::MakeRect(19.0, 88.0, 272.0, 6.0, 0.0, stripeColor));
        canvas.Children().Append(Detail::MakeRect(19.0, 97.0, 272.0, 3.5, 0.0, stripeColor));
        canvas.Children().Append(Detail::MakeRect(19.0, 103.5, 272.0, 2.0, 0.0, stripeColor));

        // 贴纸顶部状态点、状态文案与 MiDisplay 标识
        bool const hasLive = activeOutputCount > 0;
        canvas.Children().Append(Detail::MakeCircle(
            35.0, 30.0, 4.0,
            hasLive ? Ui::Rgb(0x1A, 0x9E, 0x6F) : Ui::Rgb(0x9C, 0x9C, 0xA3)));

        TextBlock statusTb;
        statusTb.Text(winrt::hstring(
            hasLive ? (std::to_wstring(activeOutputCount) + L" 路输出中") : L"已静音"));
        statusTb.FontSize(13.5);
        statusTb.FontWeight(FontWeights::SemiBold());
        statusTb.Foreground(Ui::Brush(Ui::Rgb(0x1C, 0x1D, 0x21)));
        statusTb.IsHitTestVisible(false);
        Canvas::SetLeft(statusTb, 46.0);
        Canvas::SetTop(statusTb, 21.0);
        canvas.Children().Append(statusTb);

        TextBlock brandTb;
        brandTb.Text(L"MiDisplay");
        brandTb.Width(96.0);
        brandTb.TextAlignment(TextAlignment::Right);
        brandTb.FontSize(11.5);
        brandTb.FontWeight(FontWeights::SemiBold());
        brandTb.CharacterSpacing(80);
        brandTb.Foreground(Ui::Brush(Ui::Rgb(0x63, 0x63, 0x6A)));
        brandTb.IsHitTestVisible(false);
        Canvas::SetLeft(brandTb, 182.0);
        Canvas::SetTop(brandTb, 22.5);
        canvas.Children().Append(brandTb);

        // 中窗深色胶囊槽
        canvas.Children().Append(Detail::MakeRect(
            46.0, 46.0, 218.0, 58.0, 29.0,
            Ui::Rgb(0x1D, 0x1E, 0x23), 1.8, Ui::Rgb(0xA6, 0xA7, 0xAE)));

        // 中央带窗（裁剪区 84x28 + 双卷盘余量圆 + 15 道白色刻度）
        Canvas winCanvas;
        winCanvas.Width(84.0);
        winCanvas.Height(28.0);
        winCanvas.IsHitTestVisible(false);
        RectangleGeometry winClip;
        winClip.Rect(winrt::Windows::Foundation::Rect{ 0.0f, 0.0f, 84.0f, 28.0f });
        winCanvas.Clip(winClip);
        Canvas::SetLeft(winCanvas, 113.0);
        Canvas::SetTop(winCanvas, 61.0);

        winCanvas.Children().Append(Detail::MakeRect(0.0, 0.0, 84.0, 28.0, 5.0, Ui::Rgb(0xC7, 0xC8, 0xCC)));
        winCanvas.Children().Append(Detail::MakeCircle(80.0 - 113.0, 75.0 - 61.0, 54.0, Ui::Rgb(0x3E, 0x3F, 0x46)));
        winCanvas.Children().Append(Detail::MakeCircle(230.0 - 113.0, 75.0 - 61.0, 43.0, Ui::Rgb(0x3E, 0x3F, 0x46)));
        for (int i = 0; i < 15; ++i)
        {
            double const tx = 7.0 + 5.0 * static_cast<double>(i);
            double const th = (i % 2 != 0) ? 4.0 : 7.0;
            winCanvas.Children().Append(Detail::MakeLine(tx, 1.0, tx, 1.0 + th, Ui::Rgb(0xFF, 0xFF, 0xFF), 1.2));
        }
        canvas.Children().Append(winCanvas);

        // 左右双卷轴
        vis.leftReel = Detail::AppendSpindle(canvas, 80.0, 77.0);
        vis.rightReel = Detail::AppendSpindle(canvas, 230.0, 77.0);

        // 底部磁头梯形凸台（WinUI 3 新建 Polygon 的 Points 默认为 nullptr，须显式构造 PointCollection）
        XamlPolygon bridge;
        winrt::Microsoft::UI::Xaml::Media::PointCollection bridgePoints;
        bridgePoints.Append(winrt::Windows::Foundation::Point{ 58.0f, 153.0f });
        bridgePoints.Append(winrt::Windows::Foundation::Point{ 68.0f, 130.0f });
        bridgePoints.Append(winrt::Windows::Foundation::Point{ 242.0f, 130.0f });
        bridgePoints.Append(winrt::Windows::Foundation::Point{ 252.0f, 153.0f });
        bridge.Points(bridgePoints);
        bridge.Fill(Ui::Brush(Ui::Rgb(0x25, 0x26, 0x2B)));
        bridge.Stroke(Ui::Brush(Ui::Rgb(0x45, 0x46, 0x4D)));
        bridge.StrokeThickness(1.0);
        bridge.IsHitTestVisible(false);
        canvas.Children().Append(bridge);

        // 底部定位孔
        auto const holeColor = Ui::Rgb(0x15, 0x16, 0x1B);
        canvas.Children().Append(Detail::MakeCircle(86.0, 144.0, 5.5, holeColor));
        canvas.Children().Append(Detail::MakeCircle(224.0, 144.0, 5.5, holeColor));
        canvas.Children().Append(Detail::MakeRect(112.0, 139.0, 10.0, 8.0, 2.0, holeColor));
        canvas.Children().Append(Detail::MakeRect(188.0, 139.0, 10.0, 8.0, 2.0, holeColor));

        // 5 颗固定螺丝
        Detail::AppendScrew(canvas, 13.0, 13.0);
        Detail::AppendScrew(canvas, 297.0, 13.0);
        Detail::AppendScrew(canvas, 13.0, 144.0);
        Detail::AppendScrew(canvas, 297.0, 144.0);
        Detail::AppendScrew(canvas, 155.0, 141.0);

        Viewbox vb;
        vb.Stretch(Stretch::Uniform);
        vb.Child(canvas);
        vb.IsHitTestVisible(false);
        vis.root = vb;
        return vis;
    }

    // 视图 3「监听转盘」71 道径向精密单色刻度环（168x168，严格对齐 mockup renderDialView）
    inline winrt::Microsoft::UI::Xaml::Controls::Canvas BuildDialTicksCanvas(
        int volume,
        bool muted,
        UiPalette const& palette)
    {
        using winrt::Microsoft::UI::Xaml::Controls::Canvas;

        Canvas canvas;
        canvas.Width(168.0);
        canvas.Height(168.0);
        canvas.IsHitTestVisible(false);

        int const clamped = (volume < 0) ? 0 : (volume > 100 ? 100 : volume);
        double const valueAngle = static_cast<double>(clamped) * 2.8 - 140.0;
        auto const steel = Detail::SteelColor(palette);

        constexpr double kCx = 84.0;
        constexpr double kCy = 84.0;
        constexpr double kOuterR = 81.0;

        for (int i = 0; i < 71; ++i)
        {
            double const deg = static_cast<double>(i) * 4.0 - 140.0;
            bool const major = (i % 5 == 0);
            bool const lit = !muted && (deg <= valueAngle + 0.001);
            double const len = major ? 10.0 : 5.5;
            double const innerR = kOuterR - len;
            double const rad = (deg - 90.0) * (Detail::kPi / 180.0);
            double const cosA = std::cos(rad);
            double const sinA = std::sin(rad);

            canvas.Children().Append(Detail::MakeLine(
                kCx + kOuterR * cosA,
                kCy + kOuterR * sinA,
                kCx + innerR * cosA,
                kCy + innerR * sinA,
                lit ? palette.Ink : steel,
                major ? 2.1 : 1.35,
                true));
        }

        return canvas;
    }

    // 设置页「托盘视图」3 套视图迷你矢量缩略图（180x94，严格对齐 mockup schemeThumbSvg）
    inline winrt::Microsoft::UI::Xaml::Controls::Viewbox BuildSchemeThumbnail(
        TrayProtocol::AudioRouterViewMode mode,
        UiPalette const& palette)
    {
        using winrt::Microsoft::UI::Xaml::Controls::Canvas;
        using winrt::Microsoft::UI::Xaml::Controls::Viewbox;
        using winrt::Microsoft::UI::Xaml::Media::Stretch;

        Canvas canvas;
        canvas.Width(180.0);
        canvas.Height(94.0);
        canvas.IsHitTestVisible(false);

        auto const surfaceSolid = Detail::SurfaceSolidColor(palette);
        auto const fillVol = Detail::VolumeFillColor(palette);
        auto const steel = Detail::SteelColor(palette);
        auto const hairStrong = Detail::HairStrongColor(palette);

        if (mode == TrayProtocol::AudioRouterViewMode::Tape)
        {
            // 顶部双电脑音源条
            canvas.Children().Append(Detail::MakeRect(8.0, 4.0, 79.0, 12.0, 4.5, palette.TileHover));
            canvas.Children().Append(Detail::MakeRect(8.0, 4.0, 50.0, 12.0, 4.5, fillVol));
            canvas.Children().Append(Detail::MakeRect(93.0, 4.0, 79.0, 12.0, 4.5, palette.TileHover));
            canvas.Children().Append(Detail::MakeRect(93.0, 4.0, 60.0, 12.0, 4.5, fillVol));

            // 居中磁带机身
            canvas.Children().Append(Detail::MakeRect(18.0, 21.0, 144.0, 46.0, 8.0, Ui::Rgb(0x2C, 0x2D, 0x34)));
            canvas.Children().Append(Detail::MakeRect(26.0, 26.0, 128.0, 29.0, 5.0, Ui::Rgb(0xF2, 0xF1, 0xED)));
            canvas.Children().Append(Detail::MakeRect(44.0, 34.0, 92.0, 17.0, 8.5, Ui::Rgb(0x1D, 0x1E, 0x23)));
            canvas.Children().Append(Detail::MakeCircle(62.0, 42.5, 6.5, Ui::Rgb(0xEF, 0xEF, 0xF1)));
            canvas.Children().Append(Detail::MakeCircle(62.0, 42.5, 3.2, Ui::Rgb(0x2C, 0x2D, 0x34)));
            canvas.Children().Append(Detail::MakeCircle(118.0, 42.5, 6.5, Ui::Rgb(0xEF, 0xEF, 0xF1)));
            canvas.Children().Append(Detail::MakeCircle(118.0, 42.5, 3.2, Ui::Rgb(0x2C, 0x2D, 0x34)));
            canvas.Children().Append(Detail::MakeRect(75.0, 38.0, 30.0, 9.0, 2.5, Ui::Rgb(0xC4, 0xC5, 0xC9)));

            // 下方 3 列等宽输出设备音量块（无 ABCD 预设行）
            double const tileXs[3] = { 8.0, 64.5, 121.0 };
            double const tileFills[3] = { 34.0, 24.0, 30.0 };
            for (int i = 0; i < 3; ++i)
            {
                canvas.Children().Append(Detail::MakeRect(
                    tileXs[i], 73.0, 51.0, 16.0, 5.0, surfaceSolid, 0.75, palette.Hairline));
                canvas.Children().Append(Detail::MakeRect(
                    tileXs[i], 73.0, tileFills[i], 16.0, 5.0, fillVol));
            }
        }
        else if (mode == TrayProtocol::AudioRouterViewMode::Matrix)
        {
            // 顶栏两台电脑列头
            canvas.Children().Append(Detail::MakeRect(86.0, 5.0, 41.0, 16.0, 5.0, palette.TileHover));
            canvas.Children().Append(Detail::MakeRect(132.0, 5.0, 41.0, 16.0, 5.0, palette.TileHover));

            double const rowFills[3] = { 48.0, 32.0, 40.0 };
            for (int r = 0; r < 3; ++r)
            {
                double const y = 26.0 + static_cast<double>(r) * 22.0;
                bool const on1 = (r == 0 || r == 1);
                bool const on2 = (r == 2 || r == 1);

                canvas.Children().Append(Detail::MakeRect(
                    7.0, y, 73.0, 17.0, 5.0, surfaceSolid, 0.75, palette.Hairline));
                canvas.Children().Append(Detail::MakeRect(
                    7.0, y, rowFills[r], 17.0, 5.0, fillVol));

                canvas.Children().Append(Detail::MakeRect(
                    86.0, y, 41.0, 17.0, 5.0, on1 ? palette.Ink : palette.TileHover));
                if (on1)
                {
                    canvas.Children().Append(Detail::MakeCircle(121.0, y + 5.0, 2.0, palette.Jade));
                }

                canvas.Children().Append(Detail::MakeRect(
                    132.0, y, 41.0, 17.0, 5.0, on2 ? palette.Ink : palette.TileHover));
                if (on2)
                {
                    canvas.Children().Append(Detail::MakeCircle(167.0, y + 5.0, 2.0, palette.Jade));
                }
            }
        }
        else
        {
            // 顶部横向 Dock
            canvas.Children().Append(Detail::MakeRect(16.0, 4.0, 148.0, 13.0, 6.0, palette.TileHover));
            canvas.Children().Append(Detail::MakeRect(19.0, 6.0, 38.0, 9.0, 4.5, surfaceSolid));
            canvas.Children().Append(Detail::MakeCircle(26.0, 10.5, 2.0, palette.Jade));

            // 25 道迷你刻度
            constexpr double kCx = 90.0;
            constexpr double kCy = 48.0;
            for (int i = 0; i < 25; ++i)
            {
                double const deg = static_cast<double>(i) * 10.0 - 120.0;
                double const rad = (deg - 90.0) * (Detail::kPi / 180.0);
                double const cosA = std::cos(rad);
                double const sinA = std::sin(rad);
                canvas.Children().Append(Detail::MakeLine(
                    kCx + 28.0 * cosA,
                    kCy + 28.0 * sinA,
                    kCx + 23.0 * cosA,
                    kCy + 23.0 * sinA,
                    (i <= 16) ? palette.Ink : steel,
                    (i % 4 == 0) ? 1.7 : 1.1,
                    true));
            }

            // 中央旋钮盘 + 指针 + 左右微调圆钮
            canvas.Children().Append(Detail::MakeCircle(kCx, kCy, 20.0, surfaceSolid, 1.0, hairStrong));
            {
                double const needleRad = (36.0 - 90.0) * (Detail::kPi / 180.0);
                double const cosN = std::cos(needleRad);
                double const sinN = std::sin(needleRad);
                canvas.Children().Append(Detail::MakeLine(
                    kCx + 15.0 * cosN,
                    kCy + 15.0 * sinN,
                    kCx + 9.0 * cosN,
                    kCy + 9.0 * sinN,
                    palette.Ink,
                    2.0,
                    true));
            }
            canvas.Children().Append(Detail::MakeCircle(48.0, 48.0, 7.0, palette.TileHover));
            canvas.Children().Append(Detail::MakeCircle(132.0, 48.0, 7.0, palette.TileHover));

            // 底部双音源通断条
            canvas.Children().Append(Detail::MakeRect(12.0, 75.0, 74.0, 14.0, 5.5, palette.TileHover));
            canvas.Children().Append(Detail::MakeRect(67.0, 77.0, 17.0, 10.0, 4.0, palette.Ink));
            canvas.Children().Append(Detail::MakeRect(94.0, 75.0, 74.0, 14.0, 5.5, palette.TileHover));
            canvas.Children().Append(Detail::MakeRect(149.0, 77.0, 17.0, 10.0, 4.0, surfaceSolid));
        }

        Viewbox vb;
        vb.Stretch(Stretch::Uniform);
        vb.Child(canvas);
        vb.IsHitTestVisible(false);
        return vb;
    }
} // namespace AudioRouterThumbnails
