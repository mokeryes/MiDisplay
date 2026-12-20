#include "ScreenCalibrationOverlay.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

#ifdef _WIN32

#include <windowsx.h>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

using Microsoft::WRL::ComPtr;

namespace Calibration
{
    namespace
    {
        constexpr wchar_t kCmdWindowClass[] = L"MiDisplayCalibrationOverlayCmd";
        constexpr wchar_t kPassiveWindowClass[] = L"MiDisplayCalibrationOverlayPassive";
        constexpr wchar_t kDonePillWindowClass[] = L"MiDisplayCalibrationDonePill";

        constexpr UINT kMsgSyncScene = WM_APP + 240;
        constexpr UINT kMsgMoveGuides = WM_APP + 241;
        constexpr UINT kMsgShutdown = WM_APP + 242;
        constexpr UINT kMsgThemeUpdated = WM_APP + 243;

        // 发起端顶部 Smoked Obsidian Liquid Glass 双色图例一体化「完成」轻浮层尺寸（DIP）
        constexpr float kDonePillShadowPadDip = 12.0f;
        constexpr float kDonePillWidthDip = 324.0f;
        constexpr float kDonePillHeightDip = 44.0f;
        constexpr float kDoneBtnWidthDip = 68.0f;
        constexpr float kDoneBtnHeightDip = 28.0f;

        // 拖动毫米读数胶囊尺寸（DIP）
        constexpr float kDragBadgeShadowPadDip = 8.0f;
        constexpr float kDragBadgeWidthDip = 108.0f;
        constexpr float kDragBadgeHeightDip = 32.0f;

        D2D1_COLOR_F RgbaF(uint8_t r, uint8_t g, uint8_t b, float a) noexcept
        {
            return D2D1::ColorF(
                static_cast<float>(r) / 255.0f,
                static_cast<float>(g) / 255.0f,
                static_cast<float>(b) / 255.0f,
                std::clamp(a, 0.0f, 1.0f));
        }

        // 方案 C 低饱和工业仪表双色 Token：哑光赤陶丝 (#A66B60) + 冰川青光轨 (#2AA89A / #5EEAD4) + 熏黑曜石 (#131518)
        // P4a Layout-05：可选主题视觉令牌（纯颜色；active=false 时与旧版固定配色逐字节一致）。
        std::atomic<bool> g_themeActive{ false };
        std::atomic<uint32_t> g_themeAccent{ 0 };
        std::atomic<uint32_t> g_themeSurface{ 0 };
        std::atomic<uint32_t> g_themeInk{ 0 };
        std::atomic<uint32_t> g_themeLine{ 0 };
        std::atomic<uint64_t> g_themeEpoch{ 0 };
        thread_local std::unordered_map<void const*, uint64_t> t_snapshotThemeEpoch;

        D2D1_COLOR_F ThemeOr(std::atomic<uint32_t> const& token, D2D1_COLOR_F fallback, float a) noexcept
        {
            if (!g_themeActive.load(std::memory_order_acquire)) return fallback;
            uint32_t const argb = token.load(std::memory_order_relaxed);
            return RgbaF(
                static_cast<uint8_t>((argb >> 16) & 0xFFu),
                static_cast<uint8_t>((argb >> 8) & 0xFFu),
                static_cast<uint8_t>(argb & 0xFFu),
                a);
        }

        // 方案 C 低饱和工业仪表双色 Token：哑光赤陶丝 (#A66B60) + 冰川青光轨 (#2AA89A / #5EEAD4) + 熏黑曜石 (#131518)
        D2D1_COLOR_F ColorTerracotta(float a) noexcept { return RgbaF(0xA6, 0x6B, 0x60, a); }
        D2D1_COLOR_F ColorGlacierTeal(float a) noexcept { return ThemeOr(g_themeAccent, RgbaF(0x2A, 0xA8, 0x9A, a), a); }
        D2D1_COLOR_F ColorGlacierBright(float a) noexcept { return ThemeOr(g_themeAccent, RgbaF(0x5E, 0xEA, 0xD4, a), a); }
        D2D1_COLOR_F ColorIceCore(float a) noexcept { return ThemeOr(g_themeInk, RgbaF(0xEC, 0xFE, 0xFF, a), a); }
        D2D1_COLOR_F ColorObsidian(float a) noexcept { return ThemeOr(g_themeSurface, RgbaF(0x13, 0x15, 0x18, a), a); }
        D2D1_COLOR_F ColorRulerInk(float a) noexcept { return ThemeOr(g_themeInk, RgbaF(0xE8, 0xED, 0xF2, a), a); }
        D2D1_COLOR_F ColorDoneBtnText(float a) noexcept { return ThemeOr(g_themeInk, RgbaF(0xF4, 0xF8, 0xFA, a), a); }
        D2D1_COLOR_F ColorThemeLine(D2D1_COLOR_F fallback, float a) noexcept { return ThemeOr(g_themeLine, fallback, a); }
        D2D1_COLOR_F ColorDarkBackdrop(float a) noexcept { return RgbaF(0x08, 0x0A, 0x0E, a); }
        D2D1_COLOR_F ColorGuideShadow(float a) noexcept { return RgbaF(0x0A, 0x0C, 0x10, a); }
        D2D1_COLOR_F ColorTStopShadow(float a) noexcept { return RgbaF(0x0C, 0x0E, 0x12, a); }
        D2D1_COLOR_F ColorWhite(float a) noexcept { return RgbaF(0xFF, 0xFF, 0xFF, a); }

        size_t EdgeToIndex(PeerLayout::AdjacencyEdge edge) noexcept
        {
            switch (edge)
            {
            case PeerLayout::AdjacencyEdge::Left: return 0;
            case PeerLayout::AdjacencyEdge::Right: return 1;
            case PeerLayout::AdjacencyEdge::Top: return 2;
            case PeerLayout::AdjacencyEdge::Bottom: return 3;
            }
            return 0;
        }

        // 拖动单轴蓝缝时聚焦对应校准轴辅助线（横缝→仅显示竖直铅垂线，竖缝→仅显示水平准线）；非拖动保持原样
        void ResolveActiveGuideAxes(
            OverlayScene const& scene,
            bool& showHorizGuide,
            bool& showVertGuide) noexcept
        {
            showHorizGuide = scene.hasVerticalBlueSeam;
            showVertGuide = scene.hasHorizontalBlueSeam;
            if (!scene.draggingSeamId.empty())
            {
                for (auto const& seam : scene.seams)
                {
                    if (seam.seamId == scene.draggingSeamId)
                    {
                        showHorizGuide = (seam.axis == PeerLayout::WorkspaceSeamAxis::Vertical);
                        showVertGuide = (seam.axis == PeerLayout::WorkspaceSeamAxis::Horizontal);
                        break;
                    }
                }
            }
        }

        ComPtr<IDWriteTextFormat> CreateTextFormat(
            IDWriteFactory* dw,
            float sizeDip,
            DWRITE_FONT_WEIGHT weight,
            DWRITE_TEXT_ALIGNMENT align,
            wchar_t const* fontFamily = L"Segoe UI")
        {
            ComPtr<IDWriteTextFormat> fmt;
            if (!dw) return fmt;
            if (FAILED(dw->CreateTextFormat(
                    fontFamily ? fontFamily : L"Segoe UI",
                    nullptr,
                    weight,
                    DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL,
                    sizeDip,
                    L"zh-CN",
                    &fmt)) || !fmt)
            {
                return nullptr;
            }
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            fmt->SetTextAlignment(align);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            return fmt;
        }

        ComPtr<IDWriteTextLayout> CreateTextLayout(
            IDWriteFactory* dw,
            IDWriteTextFormat* fmt,
            std::wstring const& text,
            float maxW,
            float maxH,
            bool tabular)
        {
            ComPtr<IDWriteTextLayout> layout;
            if (!dw || !fmt) return layout;
            if (FAILED(dw->CreateTextLayout(
                    text.c_str(),
                    static_cast<UINT32>(text.size()),
                    fmt,
                    (std::max)(1.0f, maxW),
                    (std::max)(1.0f, maxH),
                    &layout)) || !layout)
            {
                return nullptr;
            }
            if (tabular && !text.empty())
            {
                ComPtr<IDWriteTypography> typo;
                if (SUCCEEDED(dw->CreateTypography(&typo)) && typo)
                {
                    DWRITE_FONT_FEATURE feat{};
                    feat.nameTag = DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES;
                    feat.parameter = 1;
                    typo->AddFontFeature(feat);
                    DWRITE_TEXT_RANGE range{ 0, static_cast<UINT32>(text.size()) };
                    layout->SetTypography(typo.Get(), range);
                }
            }
            return layout;
        }

        void DrawCornerBracket(
            ID2D1RenderTarget* rt,
            ID2D1Factory* factory,
            ID2D1Brush* brush,
            ID2D1StrokeStyle* style,
            float cx,
            float cy,
            float dx,
            float dy,
            float arm,
            float strokeW)
        {
            if (!rt || !factory || !brush) return;
            ComPtr<ID2D1PathGeometry> geom;
            if (FAILED(factory->CreatePathGeometry(&geom)) || !geom) return;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(geom->Open(&sink)) || !sink) return;
            sink->BeginFigure(D2D1::Point2F(cx + dx * arm, cy), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(cx, cy));
            sink->AddLine(D2D1::Point2F(cx, cy + dy * arm));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            if (SUCCEEDED(sink->Close()))
            {
                rt->DrawGeometry(geom.Get(), brush, strokeW, style);
            }
        }

        void DrawChevronPath(
            ID2D1RenderTarget* rt,
            ID2D1Factory* factory,
            ID2D1Brush* brush,
            ID2D1StrokeStyle* style,
            D2D1_POINT_2F p0,
            D2D1_POINT_2F apex,
            D2D1_POINT_2F p2,
            float strokeW)
        {
            if (!rt || !factory || !brush) return;
            ComPtr<ID2D1PathGeometry> geom;
            if (FAILED(factory->CreatePathGeometry(&geom)) || !geom) return;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(geom->Open(&sink)) || !sink) return;
            sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(apex);
            sink->AddLine(p2);
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            if (SUCCEEDED(sink->Close()))
            {
                rt->DrawGeometry(geom.Get(), brush, strokeW, style);
            }
        }

        // 方案 C 熏黑曜石游标滑块手柄（常态 94×36 DIP，悬停/拖动 102×40 DIP，短缝等比缩放）
        void DrawVernierHandle(
            ID2D1RenderTarget* rt,
            ID2D1Factory* factory,
            float cx,
            float cy,
            bool vertical,
            bool highlighted,
            float capScale)
        {
            if (!rt || !factory || capScale <= 0.05f) return;

            float const tangentLen = (highlighted ? 102.0f : 94.0f) * capScale;
            float const depth = (highlighted ? 40.0f : 36.0f) * capScale;
            float const pillW = vertical ? depth : tangentLen;
            float const pillH = vertical ? tangentLen : depth;
            D2D1_RECT_F const pr = D2D1::RectF(
                cx - pillW * 0.5f,
                cy - pillH * 0.5f,
                cx + pillW * 0.5f,
                cy + pillH * 0.5f);
            float const r = (std::min)(pillW, pillH) * 0.5f;
            float const borderW = (highlighted ? 2.0f : 1.5f) * capScale;
            float const innerRimW = 1.0f * capScale;

            // 1. 柔和外阴影
            ComPtr<ID2D1SolidColorBrush> shadowBrush;
            rt->CreateSolidColorBrush(RgbaF(0, 0, 0, highlighted ? 0.34f : 0.24f), &shadowBrush);
            if (shadowBrush)
            {
                float const sPad = 2.0f * capScale;
                float const sOffY = 1.5f * capScale;
                D2D1_RECT_F const sr = D2D1::RectF(
                    pr.left - sPad,
                    pr.top - sPad + sOffY,
                    pr.right + sPad,
                    pr.bottom + sPad + sOffY);
                rt->FillRoundedRectangle(D2D1::RoundedRect(sr, r + sPad * 0.5f, r + sPad * 0.5f), shadowBrush.Get());
            }

            // 2. 熏黑曜石底 (#131518 @ 0.88 / 0.95) + 冰川青外描边 (1.5 / 2.0 DIP) + 内缘 1.0 DIP 镜面亮丝 (#FFFFFF @ 0.18)
            ComPtr<ID2D1SolidColorBrush> bgBrush;
            ComPtr<ID2D1SolidColorBrush> rimBrush;
            ComPtr<ID2D1SolidColorBrush> specBrush;
            rt->CreateSolidColorBrush(ColorObsidian(highlighted ? 0.95f : 0.88f), &bgBrush);
            rt->CreateSolidColorBrush(
                highlighted ? ColorGlacierBright(0.98f) : ColorGlacierTeal(0.82f),
                &rimBrush);
            rt->CreateSolidColorBrush(ColorWhite(0.18f), &specBrush);

            if (bgBrush)
            {
                rt->FillRoundedRectangle(D2D1::RoundedRect(pr, r, r), bgBrush.Get());
            }
            if (rimBrush)
            {
                float const halfBorder = borderW * 0.5f;
                D2D1_RECT_F const strokeRect = D2D1::RectF(
                    pr.left + halfBorder,
                    pr.top + halfBorder,
                    pr.right - halfBorder,
                    pr.bottom - halfBorder);
                float const strokeR = (std::max)(1.0f, r - halfBorder);
                rt->DrawRoundedRectangle(D2D1::RoundedRect(strokeRect, strokeR, strokeR), rimBrush.Get(), borderW);
            }
            if (specBrush)
            {
                float const innerInset = borderW + innerRimW * 0.5f;
                if ((pr.right - pr.left) > innerInset * 2.0f + 2.0f
                    && (pr.bottom - pr.top) > innerInset * 2.0f + 2.0f)
                {
                    D2D1_RECT_F const innerRect = D2D1::RectF(
                        pr.left + innerInset,
                        pr.top + innerInset,
                        pr.right - innerInset,
                        pr.bottom - innerInset);
                    float const innerR = (std::max)(1.0f, r - innerInset);
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(innerRect, innerR, innerR), specBrush.Get(), innerRimW);
                }
            }

            // 3. 精密机械矢量图标：双翼纤细 chevron + 中央 3 道精密防滑滚花短线
            ComPtr<ID2D1StrokeStyle> roundStyle;
            D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
                D2D1_CAP_STYLE_ROUND,
                D2D1_CAP_STYLE_ROUND,
                D2D1_CAP_STYLE_ROUND,
                D2D1_LINE_JOIN_ROUND);
            factory->CreateStrokeStyle(sp, nullptr, 0, &roundStyle);

            ComPtr<ID2D1SolidColorBrush> chevronBrush;
            ComPtr<ID2D1SolidColorBrush> knurlBrush;
            rt->CreateSolidColorBrush(
                highlighted ? ColorIceCore(0.98f) : ColorRulerInk(0.92f),
                &chevronBrush);
            rt->CreateSolidColorBrush(
                highlighted ? ColorGlacierBright(0.96f) : ColorGlacierTeal(0.88f),
                &knurlBrush);

            float const chevronStrokeW = 2.2f * capScale;
            float const chevronApexOffset = (highlighted ? 29.5f : 28.0f) * capScale; // 激活态向外舒张 1.5 DIP
            float const chevronWingDepth = 5.5f * capScale;
            float const chevronHalfSpread = 6.0f * capScale;

            float const knurlHalfLen = 6.0f * capScale; // 总长 12 DIP
            float const knurlSpacing = 4.5f * capScale;
            float const knurlStrokeW = 1.6f * capScale;

            if (vertical)
            {
                // 竖缝：上 ⌃ 下 ⌄
                if (chevronBrush)
                {
                    float const topApexY = cy - chevronApexOffset;
                    DrawChevronPath(
                        rt, factory, chevronBrush.Get(), roundStyle.Get(),
                        D2D1::Point2F(cx - chevronHalfSpread, topApexY + chevronWingDepth),
                        D2D1::Point2F(cx, topApexY),
                        D2D1::Point2F(cx + chevronHalfSpread, topApexY + chevronWingDepth),
                        chevronStrokeW);

                    float const botApexY = cy + chevronApexOffset;
                    DrawChevronPath(
                        rt, factory, chevronBrush.Get(), roundStyle.Get(),
                        D2D1::Point2F(cx - chevronHalfSpread, botApexY - chevronWingDepth),
                        D2D1::Point2F(cx, botApexY),
                        D2D1::Point2F(cx + chevronHalfSpread, botApexY - chevronWingDepth),
                        chevronStrokeW);
                }
                // 中央 3 道水平防滑滚花短线
                if (knurlBrush)
                {
                    for (int k = -1; k <= 1; ++k)
                    {
                        float const ky = cy + static_cast<float>(k) * knurlSpacing;
                        rt->DrawLine(
                            D2D1::Point2F(cx - knurlHalfLen, ky),
                            D2D1::Point2F(cx + knurlHalfLen, ky),
                            knurlBrush.Get(),
                            knurlStrokeW,
                            roundStyle.Get());
                    }
                }
            }
            else
            {
                // 横缝：左 ‹ 右 ›
                if (chevronBrush)
                {
                    float const leftApexX = cx - chevronApexOffset;
                    DrawChevronPath(
                        rt, factory, chevronBrush.Get(), roundStyle.Get(),
                        D2D1::Point2F(leftApexX + chevronWingDepth, cy - chevronHalfSpread),
                        D2D1::Point2F(leftApexX, cy),
                        D2D1::Point2F(leftApexX + chevronWingDepth, cy + chevronHalfSpread),
                        chevronStrokeW);

                    float const rightApexX = cx + chevronApexOffset;
                    DrawChevronPath(
                        rt, factory, chevronBrush.Get(), roundStyle.Get(),
                        D2D1::Point2F(rightApexX - chevronWingDepth, cy - chevronHalfSpread),
                        D2D1::Point2F(rightApexX, cy),
                        D2D1::Point2F(rightApexX - chevronWingDepth, cy + chevronHalfSpread),
                        chevronStrokeW);
                }
                // 中央 3 道竖直防滑滚花短线
                if (knurlBrush)
                {
                    for (int k = -1; k <= 1; ++k)
                    {
                        float const kx = cx + static_cast<float>(k) * knurlSpacing;
                        rt->DrawLine(
                            D2D1::Point2F(kx, cy - knurlHalfLen),
                            D2D1::Point2F(kx, cy + knurlHalfLen),
                            knurlBrush.Get(),
                            knurlStrokeW,
                            roundStyle.Get());
                    }
                }
            }
        }

        ComPtr<ID2D1PathGeometry> CreateMiterTrapezoidGeometry(
            ID2D1Factory* factory,
            PeerLayout::AdjacencyEdge edge,
            float thickDip,
            float spanDip)
        {
            ComPtr<ID2D1PathGeometry> geom;
            if (!factory || thickDip <= 0.5f || spanDip <= 0.5f) return geom;
            if (FAILED(factory->CreatePathGeometry(&geom)) || !geom) return nullptr;

            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(geom->Open(&sink)) || !sink) return nullptr;

            float const m = (std::min)(thickDip, spanDip * 0.5f);
            // Top / Bottom 两条 45° 斜边向对侧微扩 0.35 DIP，彻底消除拐角亚像素暗丝且防红蓝叠色紫块
            constexpr float kMiterExpandDip = 0.35f;

            switch (edge)
            {
            case PeerLayout::AdjacencyEdge::Left:
                sink->BeginFigure(D2D1::Point2F(0.0f, 0.0f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(m, m));
                sink->AddLine(D2D1::Point2F(m, spanDip - m));
                sink->AddLine(D2D1::Point2F(0.0f, spanDip));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                break;

            case PeerLayout::AdjacencyEdge::Right:
                sink->BeginFigure(D2D1::Point2F(thickDip, 0.0f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(thickDip, spanDip));
                sink->AddLine(D2D1::Point2F(thickDip - m, spanDip - m));
                sink->AddLine(D2D1::Point2F(thickDip - m, m));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                break;

            case PeerLayout::AdjacencyEdge::Top:
            {
                float const eps = (std::min)(kMiterExpandDip, m);
                float const leftInnerX = (std::max)(0.0f, m - eps);
                float const rightInnerX = (std::min)(spanDip, spanDip - m + eps);
                sink->BeginFigure(D2D1::Point2F(0.0f, 0.0f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(spanDip, 0.0f));
                sink->AddLine(D2D1::Point2F(spanDip, eps));
                if (rightInnerX >= leftInnerX)
                {
                    sink->AddLine(D2D1::Point2F(rightInnerX, m));
                    sink->AddLine(D2D1::Point2F(leftInnerX, m));
                }
                else
                {
                    sink->AddLine(D2D1::Point2F(spanDip * 0.5f, m));
                }
                sink->AddLine(D2D1::Point2F(0.0f, eps));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                break;
            }

            case PeerLayout::AdjacencyEdge::Bottom:
            {
                float const eps = (std::min)(kMiterExpandDip, m);
                float const leftInnerX = (std::max)(0.0f, m - eps);
                float const rightInnerX = (std::min)(spanDip, spanDip - m + eps);
                sink->BeginFigure(D2D1::Point2F(0.0f, thickDip), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(0.0f, thickDip - eps));
                if (rightInnerX >= leftInnerX)
                {
                    sink->AddLine(D2D1::Point2F(leftInnerX, thickDip - m));
                    sink->AddLine(D2D1::Point2F(rightInnerX, thickDip - m));
                }
                else
                {
                    sink->AddLine(D2D1::Point2F(spanDip * 0.5f, thickDip - m));
                }
                sink->AddLine(D2D1::Point2F(spanDip, thickDip - eps));
                sink->AddLine(D2D1::Point2F(spanDip, thickDip));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                break;
            }
            }

            if (FAILED(sink->Close())) return nullptr;
            return geom;
        }
    } // namespace

    ScreenCalibrationOverlay::ScreenCalibrationOverlay() = default;

    ScreenCalibrationOverlay::~ScreenCalibrationOverlay()
    {
        Stop();
    }

    void ScreenCalibrationOverlay::SetOnFinishClicked(std::function<void()> callback)
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_onFinishClicked = std::move(callback);
    }

    void ScreenCalibrationOverlay::SetThemeTokens(OverlayThemeTokens const& tokens)
    {
        g_themeAccent.store(tokens.accentArgb, std::memory_order_relaxed);
        g_themeSurface.store(tokens.surfaceArgb, std::memory_order_relaxed);
        g_themeInk.store(tokens.inkArgb, std::memory_order_relaxed);
        g_themeLine.store(tokens.lineArgb, std::memory_order_relaxed);
        g_themeActive.store(tokens.active, std::memory_order_release);
        g_themeEpoch.fetch_add(1ULL, std::memory_order_acq_rel);

        HWND target = m_atomicCmdHwnd.load(std::memory_order_acquire);
        if (target && IsWindow(target) != FALSE)
        {
            PostMessageW(target, kMsgThemeUpdated, 0, 0);
        }
    }

    ScreenRectPx ScreenCalibrationOverlay::GetDonePillScreenRect() const noexcept
    {
        for (int attempt = 0; attempt < 8; ++attempt)
        {
            uint64_t const seq1 = m_donePillSeq.load(std::memory_order_acquire);
            if ((seq1 & 1ULL) != 0ULL)
            {
                continue;
            }
            bool const visible = m_donePillVisibleAtomic.load(std::memory_order_relaxed);
            ScreenRectPx rect{};
            if (visible)
            {
                rect.left = m_donePillLeftAtomic.load(std::memory_order_relaxed);
                rect.top = m_donePillTopAtomic.load(std::memory_order_relaxed);
                rect.right = m_donePillRightAtomic.load(std::memory_order_relaxed);
                rect.bottom = m_donePillBottomAtomic.load(std::memory_order_relaxed);
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            if (m_donePillSeq.load(std::memory_order_relaxed) == seq1)
            {
                return visible ? rect : ScreenRectPx{};
            }
        }
        return ScreenRectPx{};
    }

    ScreenRectPx ScreenCalibrationOverlay::GetDoneButtonScreenRect() const noexcept
    {
        for (int attempt = 0; attempt < 8; ++attempt)
        {
            uint64_t const seq1 = m_donePillSeq.load(std::memory_order_acquire);
            if ((seq1 & 1ULL) != 0ULL)
            {
                continue;
            }
            bool const visible = m_donePillVisibleAtomic.load(std::memory_order_relaxed);
            ScreenRectPx rect{};
            if (visible)
            {
                rect.left = m_doneBtnLeftAtomic.load(std::memory_order_relaxed);
                rect.top = m_doneBtnTopAtomic.load(std::memory_order_relaxed);
                rect.right = m_doneBtnRightAtomic.load(std::memory_order_relaxed);
                rect.bottom = m_doneBtnBottomAtomic.load(std::memory_order_relaxed);
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            if (m_donePillSeq.load(std::memory_order_relaxed) == seq1)
            {
                return visible ? rect : ScreenRectPx{};
            }
        }
        return ScreenRectPx{};
    }

    bool ScreenCalibrationOverlay::HitTestDoneButtonScreenPx(int x, int y) const noexcept
    {
        ScreenRectPx const btnRect = GetDoneButtonScreenRect();
        return !btnRect.IsEmpty() && btnRect.Contains(x, y);
    }

    void ScreenCalibrationOverlay::PublishDonePillRects(ScreenRectPx const& pillRect, ScreenRectPx const& btnRect) noexcept
    {
        uint64_t const cur = m_donePillSeq.load(std::memory_order_relaxed);
        m_donePillSeq.store(cur + 1ULL, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        if (pillRect.IsEmpty())
        {
            m_donePillVisibleAtomic.store(false, std::memory_order_relaxed);
            m_donePillLeftAtomic.store(0, std::memory_order_relaxed);
            m_donePillTopAtomic.store(0, std::memory_order_relaxed);
            m_donePillRightAtomic.store(0, std::memory_order_relaxed);
            m_donePillBottomAtomic.store(0, std::memory_order_relaxed);
            m_doneBtnLeftAtomic.store(0, std::memory_order_relaxed);
            m_doneBtnTopAtomic.store(0, std::memory_order_relaxed);
            m_doneBtnRightAtomic.store(0, std::memory_order_relaxed);
            m_doneBtnBottomAtomic.store(0, std::memory_order_relaxed);
        }
        else
        {
            m_donePillLeftAtomic.store(pillRect.left, std::memory_order_relaxed);
            m_donePillTopAtomic.store(pillRect.top, std::memory_order_relaxed);
            m_donePillRightAtomic.store(pillRect.right, std::memory_order_relaxed);
            m_donePillBottomAtomic.store(pillRect.bottom, std::memory_order_relaxed);
            m_doneBtnLeftAtomic.store(btnRect.left, std::memory_order_relaxed);
            m_doneBtnTopAtomic.store(btnRect.top, std::memory_order_relaxed);
            m_doneBtnRightAtomic.store(btnRect.right, std::memory_order_relaxed);
            m_doneBtnBottomAtomic.store(btnRect.bottom, std::memory_order_relaxed);
            m_donePillVisibleAtomic.store(true, std::memory_order_relaxed);
        }
        m_donePillSeq.store(cur + 2ULL, std::memory_order_release);
    }

    bool ScreenCalibrationOverlay::EnsureThreadStarted()
    {
        std::unique_lock<std::mutex> lk(m_mutex);
        if (m_stopped)
        {
            return false;
        }
        if (m_uiThread.joinable())
        {
            return m_cmdHwnd != nullptr;
        }
        m_threadReady = false;
        m_threadStartFailed = false;
        m_uiThread = std::thread([this] { UiThreadLoop(); });
        m_readyCv.wait(lk, [this] { return m_threadReady || m_threadStartFailed; });
        return m_cmdHwnd != nullptr && !m_threadStartFailed;
    }

    void ScreenCalibrationOverlay::UpdateScene(OverlayScene scene)
    {
        if (!scene.active)
        {
            Hide();
            return;
        }
        if (!EnsureThreadStarted())
        {
            return;
        }
        HWND target = nullptr;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_pendingScene = std::move(scene);
            m_sceneDirty = true;
            target = m_cmdHwnd;
        }
        if (target)
        {
            PostMessageW(target, kMsgSyncScene, 0, 0);
        }
    }

    void ScreenCalibrationOverlay::UpdateCursorMm(double xMm, double yMm, bool visible, bool dragging)
    {
        if (!std::isfinite(xMm) || !std::isfinite(yMm))
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lk(m_cursorMutex);
            m_cursorXMm = xMm;
            m_cursorYMm = yMm;
            m_cursorVisible = visible;
            m_cursorDragging = dragging;
        }
        HWND target = m_atomicCmdHwnd.load(std::memory_order_acquire);
        if (target && !m_guidePostPending.exchange(true, std::memory_order_acq_rel))
        {
            if (PostMessageW(target, kMsgMoveGuides, 0, 0) == FALSE)
            {
                m_guidePostPending.store(false, std::memory_order_release);
            }
        }
    }

    void ScreenCalibrationOverlay::Hide()
    {
        PublishDonePillRects(ScreenRectPx{}, ScreenRectPx{});
        HWND target = nullptr;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_pendingScene = OverlayScene{};
            m_pendingScene.active = false;
            m_sceneDirty = true;
            target = m_cmdHwnd;
        }
        {
            std::lock_guard<std::mutex> lk(m_cursorMutex);
            m_cursorVisible = false;
            m_cursorDragging = false;
        }
        if (target)
        {
            PostMessageW(target, kMsgSyncScene, 0, 0);
        }
    }

    void ScreenCalibrationOverlay::Stop()
    {
        PublishDonePillRects(ScreenRectPx{}, ScreenRectPx{});
        std::thread toJoin;
        HWND target = nullptr;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_stopped = true;
            target = m_cmdHwnd;
            m_cmdHwnd = nullptr;
            m_atomicCmdHwnd.store(nullptr, std::memory_order_release);
            if (m_uiThread.joinable())
            {
                toJoin = std::move(m_uiThread);
            }
        }
        if (target)
        {
            PostMessageW(target, kMsgShutdown, 0, 0);
        }
        if (toJoin.joinable())
        {
            toJoin.join();
        }
    }

    void ScreenCalibrationOverlay::UiThreadLoop()
    {
        HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSEXW existing{};
        existing.cbSize = sizeof(existing);
        if (GetClassInfoExW(inst, kCmdWindowClass, &existing) == FALSE)
        {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = &ScreenCalibrationOverlay::CommandWindowProc;
            wc.hInstance = inst;
            wc.lpszClassName = kCmdWindowClass;
            RegisterClassExW(&wc);
        }

        HWND cmd = CreateWindowExW(
            0,
            kCmdWindowClass,
            L"",
            0,
            0, 0, 0, 0,
            HWND_MESSAGE,
            nullptr,
            inst,
            this);

        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_cmdHwnd = cmd;
            m_atomicCmdHwnd.store(cmd, std::memory_order_release);
            m_threadReady = (cmd != nullptr);
            m_threadStartFailed = (cmd == nullptr);
        }
        m_readyCv.notify_all();

        if (!cmd)
        {
            return;
        }

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        ReleaseAllSurfacesOnUiThread();
        PublishDonePillRects(ScreenRectPx{}, ScreenRectPx{});

        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_atomicCmdHwnd.store(nullptr, std::memory_order_release);
            m_cmdHwnd = nullptr;
        }
        SetWindowLongPtrW(cmd, GWLP_USERDATA, 0);
        DestroyWindow(cmd);
    }

    LRESULT CALLBACK ScreenCalibrationOverlay::CommandWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == WM_NCCREATE)
        {
            auto const* cs = reinterpret_cast<CREATESTRUCTW const*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* self = reinterpret_cast<ScreenCalibrationOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

        switch (msg)
        {
        case kMsgSyncScene:
        {
            OverlayScene scene{};
            bool hasScene = false;
            {
                std::lock_guard<std::mutex> lk(self->m_mutex);
                if (self->m_sceneDirty)
                {
                    scene = self->m_pendingScene;
                    self->m_sceneDirty = false;
                    hasScene = true;
                }
            }
            if (hasScene)
            {
                if (scene.active)
                {
                    self->ApplySceneOnUiThread(scene);
                }
                else
                {
                    self->HideAllOnUiThread();
                }
            }
            return 0;
        }
        case kMsgMoveGuides:
        {
            self->m_guidePostPending.store(false, std::memory_order_release);
            self->ApplyCursorGuidesOnUiThread();
            return 0;
        }
        case kMsgThemeUpdated:
        {
            t_snapshotThemeEpoch.clear();
            self->m_donePillSnapshot = {};
            for (auto& [_, pool] : self->m_screenPool)
            {
                for (auto& s : pool.edgeSnapshots) s = {};
                pool.lastGuideW = 0;
                pool.lastGuideH = 0;
            }
            if (self->m_activeScene.active)
            {
                self->ApplySceneOnUiThread(self->m_activeScene);
            }
            return 0;
        }
        case kMsgShutdown:
        {
            self->HideAllOnUiThread();
            PostQuitMessage(0);
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }

    LRESULT CALLBACK ScreenCalibrationOverlay::PassiveWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg)
        {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }

    LRESULT CALLBACK ScreenCalibrationOverlay::DonePillWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == WM_NCCREATE)
        {
            auto const* cs = reinterpret_cast<CREATESTRUCTW const*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* self = reinterpret_cast<ScreenCalibrationOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);
        return self->HandleDonePillMessage(hwnd, msg, wParam, lParam);
    }

    bool ScreenCalibrationOverlay::EnsureGraphicsResources()
    {
        if (!m_d2dFactory)
        {
            if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, m_d2dFactory.GetAddressOf())) || !m_d2dFactory)
            {
                return false;
            }
        }
        if (!m_dwriteFactory)
        {
            if (FAILED(DWriteCreateFactory(
                    DWRITE_FACTORY_TYPE_SHARED,
                    __uuidof(IDWriteFactory),
                    reinterpret_cast<IUnknown**>(m_dwriteFactory.GetAddressOf()))) || !m_dwriteFactory)
            {
                return false;
            }
        }
        if (!m_dcTarget)
        {
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f,
                96.0f,
                D2D1_RENDER_TARGET_USAGE_NONE,
                D2D1_FEATURE_LEVEL_DEFAULT);
            if (FAILED(m_d2dFactory->CreateDCRenderTarget(&props, m_dcTarget.GetAddressOf())) || !m_dcTarget)
            {
                return false;
            }
            m_dcTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            m_dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        }
        return true;
    }

    void ScreenCalibrationOverlay::ReleaseAllSurfacesOnUiThread()
    {
        for (auto& kv : m_screenPool)
        {
            for (auto& e : kv.second.edges) DestroySurface(e);
            DestroySurface(kv.second.horizGuide);
            DestroySurface(kv.second.vertGuide);
        }
        m_screenPool.clear();
        if (m_donePill.hwnd)
        {
            SetWindowLongPtrW(m_donePill.hwnd, GWLP_USERDATA, 0);
        }
        DestroySurface(m_donePill);
        m_donePillSnapshot = {};
        DestroySurface(m_dragBadge);
        m_dcTarget.Reset();
        m_dwriteFactory.Reset();
        m_d2dFactory.Reset();
    }

    bool ScreenCalibrationOverlay::EnsureSurfaceWindow(
        LayeredSurface& surface,
        wchar_t const* className,
        bool interactive,
        void* userData)
    {
        if (surface.hwnd && IsWindow(surface.hwnd) != FALSE)
        {
            return true;
        }
        HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSEXW existing{};
        existing.cbSize = sizeof(existing);
        if (GetClassInfoExW(inst, className, &existing) == FALSE)
        {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = interactive ? &ScreenCalibrationOverlay::DonePillWindowProc : &ScreenCalibrationOverlay::PassiveWindowProc;
            wc.hInstance = inst;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = className;
            if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            {
                return false;
            }
        }
        DWORD exStyle = WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
        if (!interactive)
        {
            exStyle |= WS_EX_TRANSPARENT;
        }
        surface.hwnd = CreateWindowExW(
            exStyle,
            className,
            L"",
            WS_POPUP,
            0, 0, 1, 1,
            nullptr,
            nullptr,
            inst,
            userData);
        surface.visible = false;
        surface.bitmapUploaded = false;
        return surface.hwnd != nullptr;
    }

    bool ScreenCalibrationOverlay::EnsureSurfaceBitmap(LayeredSurface& surface, int pixelWidth, int pixelHeight)
    {
        if (pixelWidth <= 0 || pixelHeight <= 0) return false;
        if (surface.memDc && surface.dib && surface.width == pixelWidth && surface.height == pixelHeight)
        {
            return true;
        }
        ReleaseSurfaceBitmap(surface);

        HDC screenDc = GetDC(nullptr);
        surface.memDc = CreateCompatibleDC(screenDc);
        ReleaseDC(nullptr, screenDc);
        if (!surface.memDc) return false;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = pixelWidth;
        bmi.bmiHeader.biHeight = -pixelHeight; // top-down 32bpp premultiplied DIB
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        surface.dib = CreateDIBSection(surface.memDc, &bmi, DIB_RGB_COLORS, &surface.bits, nullptr, 0);
        if (!surface.dib || !surface.bits)
        {
            ReleaseSurfaceBitmap(surface);
            return false;
        }
        surface.oldBmp = SelectObject(surface.memDc, surface.dib);
        surface.width = pixelWidth;
        surface.height = pixelHeight;
        surface.bitmapUploaded = false;
        return true;
    }

    void ScreenCalibrationOverlay::ReleaseSurfaceBitmap(LayeredSurface& surface)
    {
        if (surface.memDc && surface.oldBmp)
        {
            SelectObject(surface.memDc, surface.oldBmp);
            surface.oldBmp = nullptr;
        }
        if (surface.dib)
        {
            DeleteObject(surface.dib);
            surface.dib = nullptr;
        }
        if (surface.memDc)
        {
            DeleteDC(surface.memDc);
            surface.memDc = nullptr;
        }
        surface.bits = nullptr;
        surface.width = 0;
        surface.height = 0;
        surface.bitmapUploaded = false;
    }

    void ScreenCalibrationOverlay::DestroySurface(LayeredSurface& surface)
    {
        if (surface.hwnd)
        {
            DestroyWindow(surface.hwnd);
            surface.hwnd = nullptr;
        }
        surface.visible = false;
        ReleaseSurfaceBitmap(surface);
    }

    bool ScreenCalibrationOverlay::PresentSurface(LayeredSurface& surface, int x, int y, uint8_t alpha)
    {
        if (!surface.hwnd || !surface.memDc || surface.width <= 0 || surface.height <= 0)
        {
            return false;
        }
        POINT dstPos{ x, y };
        SIZE wndSize{ surface.width, surface.height };
        POINT srcPos{ 0, 0 };
        BLENDFUNCTION blend{};
        blend.BlendOp = AC_SRC_OVER;
        blend.SourceConstantAlpha = alpha;
        blend.AlphaFormat = AC_SRC_ALPHA;

        BOOL ok = UpdateLayeredWindow(
            surface.hwnd,
            nullptr,
            &dstPos,
            &wndSize,
            surface.memDc,
            &srcPos,
            0,
            &blend,
            ULW_ALPHA);
        if (!ok) return false;

        surface.lastX = x;
        surface.lastY = y;
        surface.bitmapUploaded = true;
        if (!surface.visible || IsWindowVisible(surface.hwnd) == FALSE)
        {
            SetWindowPos(
                surface.hwnd,
                HWND_TOPMOST,
                x,
                y,
                0,
                0,
                SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOREDRAW);
            surface.visible = true;
        }
        return true;
    }

    void ScreenCalibrationOverlay::MoveGuideSurfaceFast(LayeredSurface& surface, int x, int y)
    {
        if (!surface.hwnd || !surface.bitmapUploaded)
        {
            return;
        }
        if (surface.visible && surface.lastX == x && surface.lastY == y)
        {
            return;
        }
        if (!surface.visible)
        {
            // 首次显现（或移入该屏物理区间）：复用已上传 DWM 分层位图，零重绘展示并置顶
            SetWindowPos(
                surface.hwnd,
                HWND_TOPMOST,
                x,
                y,
                0,
                0,
                SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOREDRAW);
            surface.visible = true;
            surface.lastX = x;
            surface.lastY = y;
            return;
        }
        // 120/160Hz 热路径：仅调用 SetWindowPos(..., SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOREDRAW)
        SetWindowPos(
            surface.hwnd,
            nullptr,
            x,
            y,
            0,
            0,
            SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOREDRAW);
        surface.lastX = x;
        surface.lastY = y;
    }

    void ScreenCalibrationOverlay::HideSurface(LayeredSurface& surface)
    {
        if (surface.hwnd && (surface.visible || IsWindowVisible(surface.hwnd) != FALSE))
        {
            ShowWindow(surface.hwnd, SW_HIDE);
        }
        surface.visible = false;
    }

    void ScreenCalibrationOverlay::HideAllOnUiThread()
    {
        m_activeScene.active = false;
        for (auto& kv : m_screenPool)
        {
            for (auto& e : kv.second.edges) HideSurface(e);
            for (auto& snap : kv.second.edgeSnapshots) snap = {};
            HideSurface(kv.second.horizGuide);
            HideSurface(kv.second.vertGuide);
        }
        m_doneHover = false;
        m_donePressed = false;
        m_doneTrackingMouse = false;
        HideSurface(m_donePill);
        m_donePillSnapshot = {};
        HideSurface(m_dragBadge);
        PublishDonePillRects(ScreenRectPx{}, ScreenRectPx{});
    }

    void ScreenCalibrationOverlay::ApplySceneOnUiThread(OverlayScene const& scene)
    {
        m_activeScene = scene;
        if (!EnsureGraphicsResources())
        {
            return;
        }

        // 1. 隐藏已不在活跃列表中的显示器表面池，保留按 gdiDeviceName 键复用的活跃池
        std::unordered_set<std::wstring> activeKeys;
        activeKeys.reserve(scene.displays.size());
        for (auto const& d : scene.displays)
        {
            if (!d.gdiDeviceName.empty())
            {
                activeKeys.insert(d.gdiDeviceName);
            }
        }
        for (auto& kv : m_screenPool)
        {
            if (activeKeys.count(kv.first) == 0)
            {
                for (auto& e : kv.second.edges) HideSurface(e);
                for (auto& snap : kv.second.edgeSnapshots) snap = {};
                HideSurface(kv.second.horizGuide);
                HideSurface(kv.second.vertGuide);
            }
        }

        // 2. 为每块活跃屏渲染 4 条 76 DIP 红/蓝光晕窄条（逐边脏检查跳过未变化边）+ 预生成 4 DIP 辅助线位图池
        constexpr std::array<PeerLayout::AdjacencyEdge, 4> kEdges = {
            PeerLayout::AdjacencyEdge::Left,
            PeerLayout::AdjacencyEdge::Right,
            PeerLayout::AdjacencyEdge::Top,
            PeerLayout::AdjacencyEdge::Bottom,
        };
        for (auto const& disp : scene.displays)
        {
            if (disp.gdiDeviceName.empty() || disp.boundsPx.IsEmpty())
            {
                continue;
            }
            auto& pool = m_screenPool[disp.gdiDeviceName];
            for (auto edge : kEdges)
            {
                size_t const idx = EdgeToIndex(edge);
                RenderEdgeStripOnUiThread(pool.edges[idx], pool.edgeSnapshots[idx], disp, edge, scene);
            }
            EnsureGuideBitmapsOnUiThread(pool, disp);
        }

        // 3. 拖动时的毫米偏移读数胶囊
        RenderDragBadgeOnUiThread(scene);

        // 4. 发起端顶部 Liquid Glass「完成」轻浮层（仅 localHostId == initiatorHostId 显示）
        if (scene.isInitiator && !scene.displays.empty())
        {
            RenderDonePillOnUiThread(scene);
        }
        else
        {
            HideSurface(m_donePill);
            m_donePillSnapshot = {};
            PublishDonePillRects(ScreenRectPx{}, ScreenRectPx{});
        }

        // 5. 同步当前光标位置的辅助线
        ApplyCursorGuidesOnUiThread();
    }

    void ScreenCalibrationOverlay::RenderEdgeStripOnUiThread(
        LayeredSurface& surface,
        EdgeStripRenderSnapshot& snapshot,
        LocalDisplayCalibrationSurfaceSpec const& disp,
        PeerLayout::AdjacencyEdge edge,
        OverlayScene const& scene)
    {
        if (!EnsureGraphicsResources() || !m_dcTarget || !m_d2dFactory)
        {
            return;
        }
        if (!EnsureSurfaceWindow(surface, kPassiveWindowClass, /*interactive=*/false, nullptr))
        {
            return;
        }
        double const scale = (disp.dpiScale > 0.1) ? disp.dpiScale : 1.0;
        int const stripPx = (std::max)(2, static_cast<int>(std::lround(kEdgeStripThicknessDip * scale)));
        bool const isVertical = (edge == PeerLayout::AdjacencyEdge::Left || edge == PeerLayout::AdjacencyEdge::Right);

        int pxW = isVertical ? stripPx : disp.boundsPx.Width();
        int pxH = isVertical ? disp.boundsPx.Height() : stripPx;
        if (pxW <= 0 || pxH <= 0)
        {
            HideSurface(surface);
            snapshot = {};
            return;
        }

        auto const& segments = disp.border.SegmentsFor(edge);
        bool const hasValidMm = (disp.placement.widthMm > 0.0 && disp.placement.heightMm > 0.0
            && std::isfinite(disp.placement.widthMm) && std::isfinite(disp.placement.heightMm)
            && std::isfinite(disp.placement.xMm) && std::isfinite(disp.placement.yMm));
        double const displaySpanDip = isVertical
            ? (static_cast<double>(disp.boundsPx.Height()) / scale)
            : (static_cast<double>(disp.boundsPx.Width()) / scale);
        double const worldOriginMm = hasValidMm
            ? (isVertical ? disp.placement.yMm : disp.placement.xMm)
            : 0.0;
        double const mmPerDip = hasValidMm
            ? ((isVertical ? disp.placement.heightMm : disp.placement.widthMm) / (std::max)(1.0, displaySpanDip))
            : 0.0;

        // 逐边增量脏检查：仅关心本边段上出现的 hover / drag 缝，未变化且窗口已可见时直接跳过 memset、D2D 重绘与 UpdateLayeredWindow
        std::string edgeHoveredSeamId;
        std::string edgeDraggingSeamId;
        for (auto const& seg : segments)
        {
            if (!seg.isBlueSeam || !seg.seamId.has_value()) continue;
            if (!scene.hoveredSeamId.empty() && *seg.seamId == scene.hoveredSeamId)
            {
                edgeHoveredSeamId = scene.hoveredSeamId;
            }
            if (!scene.draggingSeamId.empty() && *seg.seamId == scene.draggingSeamId)
            {
                edgeDraggingSeamId = scene.draggingSeamId;
            }
        }
        EdgeStripRenderSnapshot nextSnap{};
        nextSnap.valid = true;
        nextSnap.boundsPx = disp.boundsPx;
        nextSnap.dpiScale = scale;
        nextSnap.segments = segments;
        nextSnap.hoveredSeamId = std::move(edgeHoveredSeamId);
        nextSnap.draggingSeamId = std::move(edgeDraggingSeamId);
        nextSnap.worldOriginMm = worldOriginMm;
        nextSnap.mmPerDip = mmPerDip;

        uint64_t const currentThemeEpoch = g_themeEpoch.load(std::memory_order_acquire);
        auto const epochIt = t_snapshotThemeEpoch.find(&snapshot);
        bool const themeEpochMatched = (epochIt != t_snapshotThemeEpoch.end() && epochIt->second == currentThemeEpoch);

        if (surface.visible && surface.bitmapUploaded && surface.hwnd
            && IsWindowVisible(surface.hwnd) != FALSE
            && surface.width == pxW && surface.height == pxH
            && themeEpochMatched
            && snapshot.Matches(nextSnap))
        {
            return;
        }

        if (!EnsureSurfaceBitmap(surface, pxW, pxH))
        {
            return;
        }

        std::memset(surface.bits, 0, static_cast<size_t>(pxW) * static_cast<size_t>(pxH) * 4u);
        RECT bindRect{ 0, 0, pxW, pxH };
        if (FAILED(m_dcTarget->BindDC(surface.memDc, &bindRect)))
        {
            return;
        }

        float const fScale = static_cast<float>(scale);
        float const thickDip = static_cast<float>(kEdgeStripThicknessDip);
        float const spanDip = static_cast<float>(isVertical ? pxH : pxW) / fScale;

        auto drawAll = [&]() {
            m_dcTarget->BeginDraw();
            m_dcTarget->SetDpi(96.0f, 96.0f);
            m_dcTarget->SetTransform(D2D1::Matrix3x2F::Scale(fScale, fScale));
            m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

            // Pass 1：45° 斜接梯形裁剪层——仅裁剪哑光赤陶边 + 冰川青主轨与光晕，彻底消除四角叠色
            ComPtr<ID2D1PathGeometry> miterGeom = CreateMiterTrapezoidGeometry(m_d2dFactory.Get(), edge, thickDip, spanDip);
            ComPtr<ID2D1Layer> miterLayer;
            bool pushedMiterLayer = false;
            if (miterGeom && SUCCEEDED(m_dcTarget->CreateLayer(nullptr, &miterLayer)) && miterLayer)
            {
                m_dcTarget->PushLayer(
                    D2D1::LayerParameters(D2D1::InfiniteRect(), miterGeom.Get()),
                    miterLayer.Get());
                pushedMiterLayer = true;
            }

            for (auto const& seg : segments)
            {
                float const sDip = std::clamp(static_cast<float>(seg.startLogical / scale), 0.0f, spanDip);
                float const eDip = std::clamp(static_cast<float>(seg.endLogical / scale), 0.0f, spanDip);
                if (eDip - sDip < 0.5f) continue;

                bool const isTealSeam = seg.isBlueSeam;
                bool const isHovered = isTealSeam && seg.seamId.has_value() && !scene.hoveredSeamId.empty() && (*seg.seamId == scene.hoveredSeamId);
                bool const isDragging = isTealSeam && seg.seamId.has_value() && !scene.draggingSeamId.empty() && (*seg.seamId == scene.draggingSeamId);
                bool const highlighted = isHovered || isDragging;

                float const glowReachDip = isTealSeam ? (highlighted ? 46.0f : 38.0f) : 16.0f;
                float const railWidthDip = isTealSeam ? (highlighted ? 7.0f : 5.0f) : 3.0f;
                float const coreWidthDip = isTealSeam ? (highlighted ? 1.8f : 1.5f) : 0.0f;

                D2D1_RECT_F glowRect{};
                D2D1_RECT_F railRect{};
                D2D1_RECT_F coreRect{};
                D2D1_POINT_2F gradStart{};
                D2D1_POINT_2F gradEnd{};

                float const coreInsetFromEdge = (railWidthDip - coreWidthDip) * 0.5f;
                switch (edge)
                {
                case PeerLayout::AdjacencyEdge::Left:
                    glowRect = D2D1::RectF(0.0f, sDip, glowReachDip, eDip);
                    railRect = D2D1::RectF(0.0f, sDip, railWidthDip, eDip);
                    coreRect = D2D1::RectF(coreInsetFromEdge, sDip, coreInsetFromEdge + coreWidthDip, eDip);
                    gradStart = D2D1::Point2F(0.0f, sDip);
                    gradEnd = D2D1::Point2F(glowReachDip, sDip);
                    break;
                case PeerLayout::AdjacencyEdge::Right:
                    glowRect = D2D1::RectF(thickDip - glowReachDip, sDip, thickDip, eDip);
                    railRect = D2D1::RectF(thickDip - railWidthDip, sDip, thickDip, eDip);
                    coreRect = D2D1::RectF(thickDip - coreInsetFromEdge - coreWidthDip, sDip, thickDip - coreInsetFromEdge, eDip);
                    gradStart = D2D1::Point2F(thickDip, sDip);
                    gradEnd = D2D1::Point2F(thickDip - glowReachDip, sDip);
                    break;
                case PeerLayout::AdjacencyEdge::Top:
                    glowRect = D2D1::RectF(sDip, 0.0f, eDip, glowReachDip);
                    railRect = D2D1::RectF(sDip, 0.0f, eDip, railWidthDip);
                    coreRect = D2D1::RectF(sDip, coreInsetFromEdge, eDip, coreInsetFromEdge + coreWidthDip);
                    gradStart = D2D1::Point2F(sDip, 0.0f);
                    gradEnd = D2D1::Point2F(sDip, glowReachDip);
                    break;
                case PeerLayout::AdjacencyEdge::Bottom:
                    glowRect = D2D1::RectF(sDip, thickDip - glowReachDip, eDip, thickDip);
                    railRect = D2D1::RectF(sDip, thickDip - railWidthDip, eDip, thickDip);
                    coreRect = D2D1::RectF(sDip, thickDip - coreInsetFromEdge - coreWidthDip, eDip, thickDip - coreInsetFromEdge);
                    gradStart = D2D1::Point2F(sDip, thickDip);
                    gradEnd = D2D1::Point2F(sDip, thickDip - glowReachDip);
                    break;
                }

                // 1. 内晕渐变
                if (isTealSeam)
                {
                    D2D1_GRADIENT_STOP stops[4]{};
                    if (highlighted)
                    {
                        stops[0] = { 0.00f, ColorGlacierTeal(0.58f) };
                        stops[1] = { 0.28f, ColorGlacierTeal(0.24f) };
                        stops[2] = { 0.65f, ColorGlacierTeal(0.06f) };
                        stops[3] = { 1.00f, ColorGlacierTeal(0.00f) };
                    }
                    else
                    {
                        stops[0] = { 0.00f, ColorGlacierTeal(0.46f) };
                        stops[1] = { 0.32f, ColorGlacierTeal(0.14f) };
                        stops[2] = { 0.70f, ColorGlacierTeal(0.035f) };
                        stops[3] = { 1.00f, ColorGlacierTeal(0.00f) };
                    }
                    ComPtr<ID2D1GradientStopCollection> coll;
                    ComPtr<ID2D1LinearGradientBrush> gradBrush;
                    if (SUCCEEDED(m_dcTarget->CreateGradientStopCollection(stops, 4, &coll))
                        && SUCCEEDED(m_dcTarget->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(gradStart, gradEnd),
                            coll.Get(),
                            &gradBrush)))
                    {
                        m_dcTarget->FillRectangle(glowRect, gradBrush.Get());
                    }
                }
                else
                {
                    D2D1_GRADIENT_STOP stops[2] = {
                        { 0.00f, ColorTerracotta(0.22f) },
                        { 1.00f, ColorTerracotta(0.00f) },
                    };
                    ComPtr<ID2D1GradientStopCollection> coll;
                    ComPtr<ID2D1LinearGradientBrush> gradBrush;
                    if (SUCCEEDED(m_dcTarget->CreateGradientStopCollection(stops, 2, &coll))
                        && SUCCEEDED(m_dcTarget->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(gradStart, gradEnd),
                            coll.Get(),
                            &gradBrush)))
                    {
                        m_dcTarget->FillRectangle(glowRect, gradBrush.Get());
                    }
                }

                // 2. 主轨实边（赤陶 3.0 DIP / 冰川青 5.0 或 7.0 DIP）
                ComPtr<ID2D1SolidColorBrush> railBrush;
                m_dcTarget->CreateSolidColorBrush(
                    isTealSeam
                        ? (highlighted ? ColorGlacierBright(1.00f) : ColorGlacierTeal(0.96f))
                        : ColorTerracotta(0.72f),
                    &railBrush);
                if (railBrush)
                {
                    m_dcTarget->FillRectangle(railRect, railBrush.Get());
                }

                // 3. 冰川青光轨中央光学冰白亮芯 (#ECFEFF)
                if (coreWidthDip > 0.1f)
                {
                    ComPtr<ID2D1SolidColorBrush> coreBrush;
                    m_dcTarget->CreateSolidColorBrush(
                        ColorIceCore(highlighted ? 0.98f : 0.94f),
                        &coreBrush);
                    if (coreBrush)
                    {
                        m_dcTarget->FillRectangle(coreRect, coreBrush.Get());
                    }
                }
            }

            if (pushedMiterLayer)
            {
                m_dcTarget->PopLayer();
            }

            // Pass 2（45° 斜接裁剪外）：四角折角标 + 物理世界单向毫米标尺 + T 形止点 + 熏黑曜石游标滑块手柄

            // 2.1 四角精密 L 形折角标：仅在 Top 条画左上/右上、Bottom 条画左下/右下，避免重叠双画
            if ((edge == PeerLayout::AdjacencyEdge::Top || edge == PeerLayout::AdjacencyEdge::Bottom)
                && spanDip > 36.0f)
            {
                constexpr float kCornerInset = 7.5f;
                constexpr float kCornerArm = 9.0f;
                constexpr float kCornerStroke = 1.15f;

                ComPtr<ID2D1SolidColorBrush> cornerBrush;
                m_dcTarget->CreateSolidColorBrush(ColorTerracotta(0.56f), &cornerBrush);
                ComPtr<ID2D1StrokeStyle> squareStyle;
                D2D1_STROKE_STYLE_PROPERTIES csp = D2D1::StrokeStyleProperties(
                    D2D1_CAP_STYLE_SQUARE,
                    D2D1_CAP_STYLE_SQUARE,
                    D2D1_CAP_STYLE_SQUARE,
                    D2D1_LINE_JOIN_MITER);
                m_d2dFactory->CreateStrokeStyle(csp, nullptr, 0, &squareStyle);

                if (cornerBrush)
                {
                    float const cy = (edge == PeerLayout::AdjacencyEdge::Top) ? kCornerInset : (thickDip - kCornerInset);
                    float const dy = (edge == PeerLayout::AdjacencyEdge::Top) ? 1.0f : -1.0f;
                    DrawCornerBracket(m_dcTarget.Get(), m_d2dFactory.Get(), cornerBrush.Get(), squareStyle.Get(),
                        kCornerInset, cy, 1.0f, dy, kCornerArm, kCornerStroke);
                    DrawCornerBracket(m_dcTarget.Get(), m_d2dFactory.Get(), cornerBrush.Get(), squareStyle.Get(),
                        spanDip - kCornerInset, cy, -1.0f, dy, kCornerArm, kCornerStroke);
                }
            }

            // 2.2 物理世界单向对齐毫米刻度尺 + 2.3 建筑制图 T 形端点止点（复用前置脏检查已计算的 hasValidMm / worldOriginMm / mmPerDip）

            ComPtr<ID2D1SolidColorBrush> tickShadowBrush;
            ComPtr<ID2D1SolidColorBrush> labelShadowBrush;
            ComPtr<ID2D1SolidColorBrush> tStopShadowBrush;
            m_dcTarget->CreateSolidColorBrush(ColorDarkBackdrop(0.55f), &tickShadowBrush);
            m_dcTarget->CreateSolidColorBrush(ColorDarkBackdrop(0.68f), &labelShadowBrush);
            m_dcTarget->CreateSolidColorBrush(ColorTStopShadow(0.55f), &tStopShadowBrush);

            DWRITE_TEXT_ALIGNMENT const rulerAlign = (edge == PeerLayout::AdjacencyEdge::Left)
                ? DWRITE_TEXT_ALIGNMENT_LEADING
                : ((edge == PeerLayout::AdjacencyEdge::Right) ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_CENTER);
            ComPtr<IDWriteTextFormat> rulerNumFmt = m_dwriteFactory
                ? CreateTextFormat(m_dwriteFactory.Get(), 8.5f, DWRITE_FONT_WEIGHT_MEDIUM, rulerAlign, L"Consolas")
                : nullptr;

            for (auto const& seg : segments)
            {
                if (!seg.isBlueSeam) continue;
                float const sDip = std::clamp(static_cast<float>(seg.startLogical / scale), 0.0f, spanDip);
                float const eDip = std::clamp(static_cast<float>(seg.endLogical / scale), 0.0f, spanDip);
                if (eDip - sDip < 2.0f) continue;

                bool const isHovered = seg.seamId.has_value() && !scene.hoveredSeamId.empty() && (*seg.seamId == scene.hoveredSeamId);
                bool const isDragging = seg.seamId.has_value() && !scene.draggingSeamId.empty() && (*seg.seamId == scene.draggingSeamId);
                bool const highlighted = isHovered || isDragging;
                float const railW = highlighted ? 7.0f : 5.0f;

                // 物理世界单向对齐毫米刻度（worldMm = worldOriginMm + localDip * mmPerDip）
                if (hasValidMm && mmPerDip > 1e-6 && std::isfinite(mmPerDip))
                {
                    double const startWorldMm = worldOriginMm + static_cast<double>(sDip) * mmPerDip;
                    double const endWorldMm = worldOriginMm + static_cast<double>(eDip) * mmPerDip;
                    long long const firstTickMm = static_cast<long long>(std::ceil(startWorldMm / 10.0)) * 10LL;
                    long long const lastTickMm = static_cast<long long>(std::floor(endWorldMm / 10.0)) * 10LL;

                    if (lastTickMm >= firstTickMm && (lastTickMm - firstTickMm) <= 200000LL)
                    {
                        ComPtr<ID2D1SolidColorBrush> majorTickBrush;
                        ComPtr<ID2D1SolidColorBrush> minorTickBrush;
                        ComPtr<ID2D1SolidColorBrush> labelBrush;
                        m_dcTarget->CreateSolidColorBrush(
                            highlighted ? ColorIceCore(0.88f) : ColorRulerInk(0.72f),
                            &majorTickBrush);
                        m_dcTarget->CreateSolidColorBrush(
                            highlighted ? ColorRulerInk(0.55f) : ColorRulerInk(0.38f),
                            &minorTickBrush);
                        m_dcTarget->CreateSolidColorBrush(
                            highlighted ? ColorIceCore(0.88f) : ColorRulerInk(0.76f),
                            &labelBrush);

                        float const tickBase = railW + 1.0f;
                        float const midDip = (sDip + eDip) * 0.5f;

                        for (long long wMm = firstTickMm; wMm <= lastTickMm; wMm += 10LL)
                        {
                            float const localDip = static_cast<float>((static_cast<double>(wMm) - worldOriginMm) / mmPerDip);
                            float const snappedDip = std::floor(localDip) + 0.5f;
                            if (snappedDip < sDip + 5.0f || snappedDip > eDip - 5.0f) continue;

                            bool const isMajor = (((wMm % 50LL) + 50LL) % 50LL) == 0LL;
                            float const tickLen = isMajor ? 11.5f : 5.5f;
                            float const tickW = isMajor ? 1.15f : 0.9f;
                            float const shadowW = tickW + 1.0f;

                            D2D1_POINT_2F p0{};
                            D2D1_POINT_2F p1{};
                            switch (edge)
                            {
                            case PeerLayout::AdjacencyEdge::Left:
                                p0 = D2D1::Point2F(tickBase, snappedDip);
                                p1 = D2D1::Point2F(tickBase + tickLen, snappedDip);
                                break;
                            case PeerLayout::AdjacencyEdge::Right:
                                p0 = D2D1::Point2F(thickDip - tickBase, snappedDip);
                                p1 = D2D1::Point2F(thickDip - tickBase - tickLen, snappedDip);
                                break;
                            case PeerLayout::AdjacencyEdge::Top:
                                p0 = D2D1::Point2F(snappedDip, tickBase);
                                p1 = D2D1::Point2F(snappedDip, tickBase + tickLen);
                                break;
                            case PeerLayout::AdjacencyEdge::Bottom:
                                p0 = D2D1::Point2F(snappedDip, thickDip - tickBase);
                                p1 = D2D1::Point2F(snappedDip, thickDip - tickBase - tickLen);
                                break;
                            }

                            if (tickShadowBrush)
                            {
                                m_dcTarget->DrawLine(p0, p1, tickShadowBrush.Get(), shadowW);
                            }
                            ID2D1SolidColorBrush* fgBrush = isMajor ? majorTickBrush.Get() : minorTickBrush.Get();
                            if (fgBrush)
                            {
                                m_dcTarget->DrawLine(p0, p1, fgBrush, tickW);
                            }

                            // 主刻度（50mm 倍数）数字：避让滑块中点 > 56 DIP 且距端点 > 18 DIP
                            if (isMajor && rulerNumFmt && labelBrush && m_dwriteFactory
                                && std::fabs(snappedDip - midDip) > 56.0f
                                && snappedDip > sDip + 18.0f
                                && snappedDip < eDip - 18.0f)
                            {
                                std::wstring const numText = std::to_wstring(std::llabs(wMm));
                                D2D1_RECT_F textBox{};
                                switch (edge)
                                {
                                case PeerLayout::AdjacencyEdge::Left:
                                    textBox = D2D1::RectF(tickBase + tickLen + 4.0f, snappedDip - 7.0f, thickDip - 2.0f, snappedDip + 7.0f);
                                    break;
                                case PeerLayout::AdjacencyEdge::Right:
                                    textBox = D2D1::RectF(2.0f, snappedDip - 7.0f, thickDip - tickBase - tickLen - 4.0f, snappedDip + 7.0f);
                                    break;
                                case PeerLayout::AdjacencyEdge::Top:
                                    textBox = D2D1::RectF(snappedDip - 18.0f, tickBase + tickLen + 4.0f, snappedDip + 18.0f, tickBase + tickLen + 16.0f);
                                    break;
                                case PeerLayout::AdjacencyEdge::Bottom:
                                    textBox = D2D1::RectF(snappedDip - 18.0f, thickDip - tickBase - tickLen - 16.0f, snappedDip + 18.0f, thickDip - tickBase - tickLen - 4.0f);
                                    break;
                                }
                                float const boxW = textBox.right - textBox.left;
                                float const boxH = textBox.bottom - textBox.top;
                                if (boxW >= 8.0f && boxH >= 8.0f)
                                {
                                    auto numLayout = CreateTextLayout(m_dwriteFactory.Get(), rulerNumFmt.Get(), numText, boxW, boxH, /*tabular=*/true);
                                    if (numLayout)
                                    {
                                        if (labelShadowBrush)
                                        {
                                            m_dcTarget->DrawTextLayout(
                                                D2D1::Point2F(textBox.left + 0.8f, textBox.top + 0.8f),
                                                numLayout.Get(),
                                                labelShadowBrush.Get());
                                        }
                                        m_dcTarget->DrawTextLayout(
                                            D2D1::Point2F(textBox.left, textBox.top),
                                            numLayout.Get(),
                                            labelBrush.Get());
                                    }
                                }
                            }
                        }
                    }
                }

                // 建筑制图 T 形端点止点（起止两端，钳位距边界 >= 1.5 DIP）
                float const tStopLen = highlighted ? 18.0f : 14.0f;
                float const tReach = railW + tStopLen;
                constexpr float kTCapHalf = 3.5f;
                ComPtr<ID2D1SolidColorBrush> tStopFgBrush;
                m_dcTarget->CreateSolidColorBrush(
                    highlighted ? ColorIceCore(0.98f) : ColorGlacierBright(0.96f),
                    &tStopFgBrush);

                std::array<float, 2> const endPositions = {
                    std::clamp(sDip, 1.5f, (std::max)(1.5f, spanDip - 1.5f)),
                    std::clamp(eDip, 1.5f, (std::max)(1.5f, spanDip - 1.5f)),
                };
                for (float const endPos : endPositions)
                {
                    float const capMin = (std::max)(1.0f, endPos - kTCapHalf);
                    float const capMax = (std::min)(spanDip - 1.0f, endPos + kTCapHalf);
                    D2D1_POINT_2F stem0{};
                    D2D1_POINT_2F stem1{};
                    D2D1_POINT_2F cap0{};
                    D2D1_POINT_2F cap1{};
                    switch (edge)
                    {
                    case PeerLayout::AdjacencyEdge::Left:
                        stem0 = D2D1::Point2F(0.0f, endPos);
                        stem1 = D2D1::Point2F(tReach, endPos);
                        cap0 = D2D1::Point2F(tReach, capMin);
                        cap1 = D2D1::Point2F(tReach, capMax);
                        break;
                    case PeerLayout::AdjacencyEdge::Right:
                        stem0 = D2D1::Point2F(thickDip, endPos);
                        stem1 = D2D1::Point2F(thickDip - tReach, endPos);
                        cap0 = D2D1::Point2F(thickDip - tReach, capMin);
                        cap1 = D2D1::Point2F(thickDip - tReach, capMax);
                        break;
                    case PeerLayout::AdjacencyEdge::Top:
                        stem0 = D2D1::Point2F(endPos, 0.0f);
                        stem1 = D2D1::Point2F(endPos, tReach);
                        cap0 = D2D1::Point2F(capMin, tReach);
                        cap1 = D2D1::Point2F(capMax, tReach);
                        break;
                    case PeerLayout::AdjacencyEdge::Bottom:
                        stem0 = D2D1::Point2F(endPos, thickDip);
                        stem1 = D2D1::Point2F(endPos, thickDip - tReach);
                        cap0 = D2D1::Point2F(capMin, thickDip - tReach);
                        cap1 = D2D1::Point2F(capMax, thickDip - tReach);
                        break;
                    }
                    if (tStopShadowBrush)
                    {
                        m_dcTarget->DrawLine(stem0, stem1, tStopShadowBrush.Get(), 3.2f);
                        m_dcTarget->DrawLine(cap0, cap1, tStopShadowBrush.Get(), 3.2f);
                    }
                    if (tStopFgBrush)
                    {
                        m_dcTarget->DrawLine(stem0, stem1, tStopFgBrush.Get(), 1.5f);
                        m_dcTarget->DrawLine(cap0, cap1, tStopFgBrush.Get(), 1.5f);
                    }
                }
            }

            // 2.4 熏黑曜石游标滑块手柄（距外边内缩 10 DIP，94×36 / 102×40，完整落在 64×104 复合热区内）
            for (auto const& seg : segments)
            {
                if (!seg.isBlueSeam) continue;
                float const sDip = std::clamp(static_cast<float>(seg.startLogical / scale), 0.0f, spanDip);
                float const eDip = std::clamp(static_cast<float>(seg.endLogical / scale), 0.0f, spanDip);
                float const segLenDip = eDip - sDip;
                if (segLenDip < static_cast<float>(kBlueHandleVisibleMinDip)) continue;

                bool const isHovered = seg.seamId.has_value() && !scene.hoveredSeamId.empty() && (*seg.seamId == scene.hoveredSeamId);
                bool const isDragging = seg.seamId.has_value() && !scene.draggingSeamId.empty() && (*seg.seamId == scene.draggingSeamId);
                bool const highlighted = isHovered || isDragging;

                float const capScale = (segLenDip >= static_cast<float>(kBlueHandleFullSeamMinDip))
                    ? 1.0f
                    : (segLenDip / static_cast<float>(kBlueHandleFullSeamMinDip));
                float const depth = (highlighted ? 40.0f : 36.0f) * capScale;
                float const tangentLen = (highlighted ? 102.0f : 94.0f) * capScale;
                float const centerFromEdge = 10.0f * capScale + depth * 0.5f; // 常态 28.0 DIP，悬停 30.0 DIP
                float const minMid = (std::min)(spanDip * 0.5f, tangentLen * 0.5f + 2.0f);
                float const maxMid = (std::max)(minMid, spanDip - minMid);
                float const midSpan = std::clamp((sDip + eDip) * 0.5f, minMid, maxMid);

                float cx = 0.0f;
                float cy = 0.0f;
                switch (edge)
                {
                case PeerLayout::AdjacencyEdge::Left:   cx = centerFromEdge; cy = midSpan; break;
                case PeerLayout::AdjacencyEdge::Right:  cx = thickDip - centerFromEdge; cy = midSpan; break;
                case PeerLayout::AdjacencyEdge::Top:    cx = midSpan; cy = centerFromEdge; break;
                case PeerLayout::AdjacencyEdge::Bottom: cx = midSpan; cy = thickDip - centerFromEdge; break;
                }
                DrawVernierHandle(m_dcTarget.Get(), m_d2dFactory.Get(), cx, cy, isVertical, highlighted, capScale);
            }
        };

        drawAll();
        if (m_dcTarget->EndDraw() == D2DERR_RECREATE_TARGET)
        {
            m_dcTarget.Reset();
            if (EnsureGraphicsResources() && SUCCEEDED(m_dcTarget->BindDC(surface.memDc, &bindRect)))
            {
                drawAll();
                m_dcTarget->EndDraw();
            }
        }

        int posX = disp.boundsPx.left;
        int posY = disp.boundsPx.top;
        if (edge == PeerLayout::AdjacencyEdge::Right)
        {
            posX = disp.boundsPx.right - pxW;
        }
        else if (edge == PeerLayout::AdjacencyEdge::Bottom)
        {
            posY = disp.boundsPx.bottom - pxH;
        }
        if (PresentSurface(surface, posX, posY, 255))
        {
            snapshot = std::move(nextSnap);
            t_snapshotThemeEpoch[&snapshot] = currentThemeEpoch;
        }
    }

    void ScreenCalibrationOverlay::EnsureGuideBitmapsOnUiThread(
        DisplaySurfacePool& pool,
        LocalDisplayCalibrationSurfaceSpec const& disp)
    {
        double const scale = (disp.dpiScale > 0.1) ? disp.dpiScale : 1.0;
        int const guidePx = (std::max)(4, static_cast<int>(std::lround(kGuideLineThicknessDip * scale)));
        int const dispW = disp.boundsPx.Width();
        int const dispH = disp.boundsPx.Height();
        if (dispW <= 0 || dispH <= 0) return;

        bool showHorizGuide = false;
        bool showVertGuide = false;
        ResolveActiveGuideAxes(m_activeScene, showHorizGuide, showVertGuide);

        bool const emphasized = !m_activeScene.draggingSeamId.empty();
        bool const dimsChanged = (pool.lastGuideW != dispW || pool.lastGuideH != dispH
            || pool.lastGuideThicknessPx != guidePx || std::fabs(pool.lastScale - scale) > 1e-3
            || pool.lastGuideEmphasized != emphasized);

        if (showHorizGuide)
        {
            if (EnsureSurfaceWindow(pool.horizGuide, kPassiveWindowClass, /*interactive=*/false, nullptr)
                && (dimsChanged || !pool.horizGuide.bitmapUploaded))
            {
                RenderGuideBitmapOnUiThread(pool.horizGuide, dispW, guidePx, /*horizontal=*/true, scale, emphasized);
            }
        }
        else
        {
            HideSurface(pool.horizGuide);
        }

        if (showVertGuide)
        {
            if (EnsureSurfaceWindow(pool.vertGuide, kPassiveWindowClass, /*interactive=*/false, nullptr)
                && (dimsChanged || !pool.vertGuide.bitmapUploaded))
            {
                RenderGuideBitmapOnUiThread(pool.vertGuide, guidePx, dispH, /*horizontal=*/false, scale, emphasized);
            }
        }
        else
        {
            HideSurface(pool.vertGuide);
        }

        pool.lastGuideW = dispW;
        pool.lastGuideH = dispH;
        pool.lastGuideThicknessPx = guidePx;
        pool.lastScale = scale;
        pool.lastGuideEmphasized = emphasized;
    }

    void ScreenCalibrationOverlay::RenderGuideBitmapOnUiThread(
        LayeredSurface& surface,
        int pixelW,
        int pixelH,
        bool horizontal,
        double scale,
        bool emphasized)
    {
        if (!EnsureGraphicsResources() || !m_dcTarget)
        {
            return;
        }
        if (!EnsureSurfaceBitmap(surface, pixelW, pixelH))
        {
            return;
        }
        std::memset(surface.bits, 0, static_cast<size_t>(pixelW) * static_cast<size_t>(pixelH) * 4u);
        RECT bindRect{ 0, 0, pixelW, pixelH };
        if (FAILED(m_dcTarget->BindDC(surface.memDc, &bindRect)))
        {
            return;
        }

        float const fScale = static_cast<float>(scale > 0.1 ? scale : 1.0);
        float const wDip = static_cast<float>(pixelW) / fScale;
        float const hDip = static_cast<float>(pixelH) / fScale;

        auto drawGuide = [&]() {
            m_dcTarget->BeginDraw();
            m_dcTarget->SetDpi(96.0f, 96.0f);
            m_dcTarget->SetTransform(D2D1::Matrix3x2F::Scale(fScale, fScale));
            m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

            // 方案 C 双衬底光学冰白细丝：两侧各 1.2 DIP 熏黑暗衬 (#0A0C10 @ 0.68) + 中央 1.2 DIP 光学冰白核 (#ECFEFF @ 0.96)
            // 拖动强调态在冰白芯两侧叠加冰川青微光 (#5EEAD4 @ 0.52) 并增亮核心至 #FFFFFF
            ComPtr<ID2D1SolidColorBrush> darkRailBrush;
            ComPtr<ID2D1SolidColorBrush> accentGlowBrush;
            ComPtr<ID2D1SolidColorBrush> coreBrush;
            m_dcTarget->CreateSolidColorBrush(ColorGuideShadow(0.68f), &darkRailBrush);
            if (emphasized)
            {
                m_dcTarget->CreateSolidColorBrush(ColorGlacierBright(0.52f), &accentGlowBrush);
            }
            m_dcTarget->CreateSolidColorBrush(
                emphasized ? ColorWhite(1.00f) : ColorIceCore(0.96f),
                &coreBrush);

            if (horizontal)
            {
                float const cy = hDip * 0.5f;
                if (darkRailBrush)
                {
                    m_dcTarget->FillRectangle(D2D1::RectF(0.0f, (std::max)(0.0f, cy - 1.8f), wDip, cy - 0.6f), darkRailBrush.Get());
                    m_dcTarget->FillRectangle(D2D1::RectF(0.0f, cy + 0.6f, wDip, (std::min)(hDip, cy + 1.8f)), darkRailBrush.Get());
                }
                if (accentGlowBrush)
                {
                    m_dcTarget->FillRectangle(D2D1::RectF(0.0f, (std::max)(0.0f, cy - 1.3f), wDip, (std::min)(hDip, cy + 1.3f)), accentGlowBrush.Get());
                }
                if (coreBrush)
                {
                    m_dcTarget->FillRectangle(D2D1::RectF(0.0f, cy - 0.6f, wDip, cy + 0.6f), coreBrush.Get());
                }
            }
            else
            {
                float const cx = wDip * 0.5f;
                if (darkRailBrush)
                {
                    m_dcTarget->FillRectangle(D2D1::RectF((std::max)(0.0f, cx - 1.8f), 0.0f, cx - 0.6f, hDip), darkRailBrush.Get());
                    m_dcTarget->FillRectangle(D2D1::RectF(cx + 0.6f, 0.0f, (std::min)(wDip, cx + 1.8f), hDip), darkRailBrush.Get());
                }
                if (accentGlowBrush)
                {
                    m_dcTarget->FillRectangle(D2D1::RectF((std::max)(0.0f, cx - 1.3f), 0.0f, (std::min)(wDip, cx + 1.3f), hDip), accentGlowBrush.Get());
                }
                if (coreBrush)
                {
                    m_dcTarget->FillRectangle(D2D1::RectF(cx - 0.6f, 0.0f, cx + 0.6f, hDip), coreBrush.Get());
                }
            }
        };

        drawGuide();
        if (m_dcTarget->EndDraw() == D2DERR_RECREATE_TARGET)
        {
            m_dcTarget.Reset();
            if (EnsureGraphicsResources() && SUCCEEDED(m_dcTarget->BindDC(surface.memDc, &bindRect)))
            {
                drawGuide();
                m_dcTarget->EndDraw();
            }
        }

        // 先静默上传位图到 DWM（保持隐藏状态直到光标位置命中该屏物理区间），之后纯 SetWindowPos(SWP_NOREDRAW) 零重绘移动
        POINT dstPos{ surface.lastX, surface.lastY };
        SIZE wndSize{ surface.width, surface.height };
        POINT srcPos{ 0, 0 };
        BLENDFUNCTION blend{};
        blend.BlendOp = AC_SRC_OVER;
        blend.SourceConstantAlpha = 255;
        blend.AlphaFormat = AC_SRC_ALPHA;
        if (UpdateLayeredWindow(surface.hwnd, nullptr, &dstPos, &wndSize, surface.memDc, &srcPos, 0, &blend, ULW_ALPHA) != FALSE)
        {
            surface.bitmapUploaded = true;
        }
    }

    void ScreenCalibrationOverlay::ApplyCursorGuidesOnUiThread()
    {
        if (!m_activeScene.active)
        {
            return;
        }
        double curXMm = 0.0;
        double curYMm = 0.0;
        bool visible = false;
        {
            std::lock_guard<std::mutex> lk(m_cursorMutex);
            curXMm = m_cursorXMm;
            curYMm = m_cursorYMm;
            visible = m_cursorVisible;
        }

        bool showHorizGuide = false;
        bool showVertGuide = false;
        ResolveActiveGuideAxes(m_activeScene, showHorizGuide, showVertGuide);

        PeerLayout::Point2D cursorMm{ curXMm, curYMm };
        for (auto const& disp : m_activeScene.displays)
        {
            auto it = m_screenPool.find(disp.gdiDeviceName);
            if (it == m_screenPool.end()) continue;
            auto& pool = it->second;
            int const guidePx = (std::max)(4, pool.lastGuideThicknessPx > 0 ? pool.lastGuideThicknessPx : 4);

            if (visible && showHorizGuide)
            {
                auto targetY = ComputeGuideLinePositionPx(disp, cursorMm, guidePx, PeerLayout::WorkspaceSeamAxis::Vertical);
                if (targetY.has_value())
                {
                    MoveGuideSurfaceFast(pool.horizGuide, disp.boundsPx.left, *targetY);
                }
                else
                {
                    HideSurface(pool.horizGuide);
                }
            }
            else
            {
                HideSurface(pool.horizGuide);
            }

            if (visible && showVertGuide)
            {
                auto targetX = ComputeGuideLinePositionPx(disp, cursorMm, guidePx, PeerLayout::WorkspaceSeamAxis::Horizontal);
                if (targetX.has_value())
                {
                    MoveGuideSurfaceFast(pool.vertGuide, *targetX, disp.boundsPx.top);
                }
                else
                {
                    HideSurface(pool.vertGuide);
                }
            }
            else
            {
                HideSurface(pool.vertGuide);
            }
        }
    }

    void ScreenCalibrationOverlay::RenderDragBadgeOnUiThread(OverlayScene const& scene)
    {
        if (scene.draggingSeamId.empty())
        {
            HideSurface(m_dragBadge);
            return;
        }
        if (!EnsureGraphicsResources() || !m_dcTarget || !m_dwriteFactory)
        {
            return;
        }

        // 在本机所有活跃屏中查找当前被拖动蓝缝对应的边段，定位读数胶囊于蓝缝中点内侧 22 DIP
        LocalDisplayCalibrationSurfaceSpec const* targetDisp = nullptr;
        PeerLayout::AdjacencyEdge targetEdge = PeerLayout::AdjacencyEdge::Right;
        double midSpanLogical = 0.0;
        bool found = false;
        constexpr std::array<PeerLayout::AdjacencyEdge, 4> kEdges = {
            PeerLayout::AdjacencyEdge::Left,
            PeerLayout::AdjacencyEdge::Right,
            PeerLayout::AdjacencyEdge::Top,
            PeerLayout::AdjacencyEdge::Bottom,
        };
        for (auto const& disp : scene.displays)
        {
            for (auto edge : kEdges)
            {
                for (auto const& seg : disp.border.SegmentsFor(edge))
                {
                    if (seg.isBlueSeam && seg.seamId && *seg.seamId == scene.draggingSeamId)
                    {
                        targetDisp = &disp;
                        targetEdge = edge;
                        midSpanLogical = (seg.startLogical + seg.endLogical) * 0.5;
                        found = true;
                        break;
                    }
                }
                if (found) break;
            }
            if (found) break;
        }

        if (!found || !targetDisp || !EnsureSurfaceWindow(m_dragBadge, kPassiveWindowClass, /*interactive=*/false, nullptr))
        {
            HideSurface(m_dragBadge);
            return;
        }

        double const scale = (targetDisp->dpiScale > 0.1) ? targetDisp->dpiScale : 1.0;
        float const totalW = kDragBadgeWidthDip + kDragBadgeShadowPadDip * 2.0f;
        float const totalH = kDragBadgeHeightDip + kDragBadgeShadowPadDip * 2.0f;
        int const pxW = (std::max)(1, static_cast<int>(std::lround(totalW * scale)));
        int const pxH = (std::max)(1, static_cast<int>(std::lround(totalH * scale)));
        if (!EnsureSurfaceBitmap(m_dragBadge, pxW, pxH))
        {
            return;
        }

        std::memset(m_dragBadge.bits, 0, static_cast<size_t>(pxW) * static_cast<size_t>(pxH) * 4u);
        RECT bindRect{ 0, 0, pxW, pxH };
        if (FAILED(m_dcTarget->BindDC(m_dragBadge.memDc, &bindRect)))
        {
            return;
        }

        std::wstring const badgeText = FormatDeltaMmBadgeText(scene.draggingDeltaMm);
        float const fScale = static_cast<float>(scale);

        auto drawBadge = [&]() {
            m_dcTarget->BeginDraw();
            m_dcTarget->SetDpi(96.0f, 96.0f);
            m_dcTarget->SetTransform(D2D1::Matrix3x2F::Scale(fScale, fScale));
            m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

            D2D1_RECT_F body = D2D1::RectF(
                kDragBadgeShadowPadDip,
                kDragBadgeShadowPadDip,
                kDragBadgeShadowPadDip + kDragBadgeWidthDip,
                kDragBadgeShadowPadDip + kDragBadgeHeightDip);
            float const r = kDragBadgeHeightDip * 0.5f;

            ComPtr<ID2D1SolidColorBrush> shadowBrush;
            m_dcTarget->CreateSolidColorBrush(RgbaF(0, 0, 0, 0.28f), &shadowBrush);
            if (shadowBrush)
            {
                D2D1_RECT_F sr = D2D1::RectF(body.left - 2.0f, body.top + 1.5f, body.right + 2.0f, body.bottom + 4.5f);
                m_dcTarget->FillRoundedRectangle(D2D1::RoundedRect(sr, r + 2.0f, r + 2.0f), shadowBrush.Get());
            }

            // 方案 C 拖动读数胶囊：熏黑曜石底 (#131518 @ 0.92) + 1.0 DIP 冰川青描边 (#2AA89A @ 0.58) + 内缘 0.75 DIP 白亮丝 (@ 0.16)
            ComPtr<ID2D1SolidColorBrush> bgBrush;
            ComPtr<ID2D1SolidColorBrush> rimBrush;
            ComPtr<ID2D1SolidColorBrush> innerRimBrush;
            ComPtr<ID2D1SolidColorBrush> dotBrush;
            ComPtr<ID2D1SolidColorBrush> textBrush;
            m_dcTarget->CreateSolidColorBrush(ColorObsidian(0.92f), &bgBrush);
            m_dcTarget->CreateSolidColorBrush(ColorGlacierTeal(0.58f), &rimBrush);
            m_dcTarget->CreateSolidColorBrush(ColorWhite(0.16f), &innerRimBrush);
            m_dcTarget->CreateSolidColorBrush(ColorGlacierBright(1.00f), &dotBrush);
            m_dcTarget->CreateSolidColorBrush(ColorIceCore(0.98f), &textBrush);

            if (bgBrush) m_dcTarget->FillRoundedRectangle(D2D1::RoundedRect(body, r, r), bgBrush.Get());
            if (rimBrush) m_dcTarget->DrawRoundedRectangle(D2D1::RoundedRect(body, r, r), rimBrush.Get(), 1.0f);
            if (innerRimBrush)
            {
                D2D1_RECT_F const innerBody = D2D1::RectF(body.left + 1.0f, body.top + 1.0f, body.right - 1.0f, body.bottom - 1.0f);
                m_dcTarget->DrawRoundedRectangle(D2D1::RoundedRect(innerBody, r - 1.0f, r - 1.0f), innerRimBrush.Get(), 0.75f);
            }

            // 左侧 6 DIP 冰川青状态微圆点 (#5EEAD4)
            if (dotBrush)
            {
                float const dotCx = body.left + 15.0f;
                float const dotCy = (body.top + body.bottom) * 0.5f;
                m_dcTarget->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotCx, dotCy), 3.0f, 3.0f), dotBrush.Get());
            }

            // 右侧等宽数字 ±N mm (14 DIP SemiBold #ECFEFF)
            float const textLeft = body.left + 23.0f;
            float const textW = (std::max)(10.0f, body.right - textLeft - 8.0f);
            auto fmt = CreateTextFormat(m_dwriteFactory.Get(), 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
            auto layout = CreateTextLayout(m_dwriteFactory.Get(), fmt.Get(), badgeText, textW, kDragBadgeHeightDip, /*tabular=*/true);
            if (layout && textBrush)
            {
                m_dcTarget->DrawTextLayout(D2D1::Point2F(textLeft, body.top), layout.Get(), textBrush.Get());
            }
        };

        drawBadge();
        if (m_dcTarget->EndDraw() == D2DERR_RECREATE_TARGET)
        {
            m_dcTarget.Reset();
            if (EnsureGraphicsResources() && SUCCEEDED(m_dcTarget->BindDC(m_dragBadge.memDc, &bindRect)))
            {
                drawBadge();
                m_dcTarget->EndDraw();
            }
        }

        // 距边内缩 86 DIP（完全避让 76 DIP 光晕与 88×52 悬停胶囊），并优先跟随当前光标切向坐标
        int const insetPx = static_cast<int>(std::lround(kDragBadgeEdgeInsetDip * scale));
        int const padPx = static_cast<int>(std::lround(kDragBadgeShadowPadDip * scale));
        int const bodyPxW = static_cast<int>(std::lround(kDragBadgeWidthDip * scale));
        int const bodyPxH = static_cast<int>(std::lround(kDragBadgeHeightDip * scale));

        bool hasCursor = false;
        double curXMm = 0.0;
        double curYMm = 0.0;
        {
            std::lock_guard<std::mutex> lk(m_cursorMutex);
            hasCursor = m_cursorVisible;
            curXMm = m_cursorXMm;
            curYMm = m_cursorYMm;
        }
        int tangentAnchorX = targetDisp->boundsPx.left + static_cast<int>(std::lround(midSpanLogical));
        int tangentAnchorY = targetDisp->boundsPx.top + static_cast<int>(std::lround(midSpanLogical));
        if (hasCursor)
        {
            auto curPt = PeerLayout::PhysicalMmToLogicalPoint(
                targetDisp->descriptor,
                targetDisp->placement,
                PeerLayout::Point2D{ curXMm, curYMm });
            tangentAnchorX = static_cast<int>(std::lround(curPt.x));
            tangentAnchorY = static_cast<int>(std::lround(curPt.y));
        }

        int bx = targetDisp->boundsPx.left + insetPx;
        int by = targetDisp->boundsPx.top + insetPx;
        switch (targetEdge)
        {
        case PeerLayout::AdjacencyEdge::Left:
            bx = targetDisp->boundsPx.left + insetPx;
            by = tangentAnchorY - bodyPxH / 2;
            break;
        case PeerLayout::AdjacencyEdge::Right:
            bx = targetDisp->boundsPx.right - insetPx - bodyPxW;
            by = tangentAnchorY - bodyPxH / 2;
            break;
        case PeerLayout::AdjacencyEdge::Top:
            bx = tangentAnchorX - bodyPxW / 2;
            by = targetDisp->boundsPx.top + insetPx;
            break;
        case PeerLayout::AdjacencyEdge::Bottom:
            bx = tangentAnchorX - bodyPxW / 2;
            by = targetDisp->boundsPx.bottom - insetPx - bodyPxH;
            break;
        }
        bx = std::clamp(bx, targetDisp->boundsPx.left + 8, (std::max)(targetDisp->boundsPx.left + 8, targetDisp->boundsPx.right - bodyPxW - 8));
        by = std::clamp(by, targetDisp->boundsPx.top + 8, (std::max)(targetDisp->boundsPx.top + 8, targetDisp->boundsPx.bottom - bodyPxH - 8));
        PresentSurface(m_dragBadge, bx - padPx, by - padPx, 255);
    }

    void ScreenCalibrationOverlay::RenderDonePillOnUiThread(OverlayScene const& scene)
    {
        if (!EnsureGraphicsResources() || !m_dcTarget || !m_d2dFactory || !m_dwriteFactory)
        {
            return;
        }
        LocalDisplayCalibrationSurfaceSpec const* hostDisp = nullptr;
        if (!scene.initiatorGdiDeviceName.empty())
        {
            for (auto const& d : scene.displays)
            {
                if (d.gdiDeviceName == scene.initiatorGdiDeviceName)
                {
                    hostDisp = &d;
                    break;
                }
            }
        }
        if (!hostDisp)
        {
            for (auto const& d : scene.displays)
            {
                if (d.isPrimary)
                {
                    hostDisp = &d;
                    break;
                }
            }
        }
        if (!hostDisp && !scene.displays.empty())
        {
            hostDisp = &scene.displays.front();
        }
        if (!hostDisp || !EnsureSurfaceWindow(m_donePill, kDonePillWindowClass, /*interactive=*/true, this))
        {
            HideSurface(m_donePill);
            m_donePillSnapshot = {};
            PublishDonePillRects(ScreenRectPx{}, ScreenRectPx{});
            return;
        }

        double const scale = (hostDisp->dpiScale > 0.1) ? hostDisp->dpiScale : 1.0;

        // 预计算定位矩形用于 Done Pill 增量脏检查：未变化且已可见时直接跳过重绘与 SetWindowPos
        ScreenRectPx const work = !hostDisp->workAreaPx.IsEmpty() ? hostDisp->workAreaPx : hostDisp->boundsPx;
        int const padPx = static_cast<int>(std::lround(kDonePillShadowPadDip * scale));
        int const bodyPxW = static_cast<int>(std::lround(kDonePillWidthDip * scale));
        int const bodyPxH = static_cast<int>(std::lround(kDonePillHeightDip * scale));
        int const physTopMinY = hostDisp->boundsPx.top + static_cast<int>(std::lround(kDonePillTopMarginDip * scale));
        int const workTopMinY = work.top + static_cast<int>(std::lround(kDonePillWorkAreaMinTopMarginDip * scale));

        int const bodyLeft = work.left + (work.Width() - bodyPxW) / 2;
        int const bodyTop = (std::max)(physTopMinY, workTopMinY);
        int const winX = bodyLeft - padPx;
        int const winY = bodyTop - padPx;
        ScreenRectPx const screenBodyRect{ bodyLeft, bodyTop, bodyLeft + bodyPxW, bodyTop + bodyPxH };

        DonePillRenderSnapshot nextPillSnap{};
        nextPillSnap.valid = true;
        nextPillSnap.showDonePill = true;
        nextPillSnap.donePillRect = screenBodyRect;
        nextPillSnap.doneHovered = m_doneHover;
        nextPillSnap.donePressed = m_donePressed;
        nextPillSnap.dpiScale = scale;

        uint64_t const currentThemeEpoch = g_themeEpoch.load(std::memory_order_acquire);
        auto const pillEpochIt = t_snapshotThemeEpoch.find(&m_donePillSnapshot);
        bool const pillThemeMatched = (pillEpochIt != t_snapshotThemeEpoch.end() && pillEpochIt->second == currentThemeEpoch);

        if (m_donePill.visible && m_donePill.bitmapUploaded && m_donePill.hwnd
            && IsWindowVisible(m_donePill.hwnd) != FALSE
            && pillThemeMatched
            && m_donePillSnapshot.Matches(nextPillSnap))
        {
            return;
        }

        m_donePillScale = scale;

        float const totalW = kDonePillWidthDip + kDonePillShadowPadDip * 2.0f;
        float const totalH = kDonePillHeightDip + kDonePillShadowPadDip * 2.0f;
        int const pxW = (std::max)(1, static_cast<int>(std::lround(totalW * scale)));
        int const pxH = (std::max)(1, static_cast<int>(std::lround(totalH * scale)));
        if (!EnsureSurfaceBitmap(m_donePill, pxW, pxH))
        {
            return;
        }

        m_donePillBodyDip = D2D1::RectF(
            kDonePillShadowPadDip,
            kDonePillShadowPadDip,
            kDonePillShadowPadDip + kDonePillWidthDip,
            kDonePillShadowPadDip + kDonePillHeightDip);
        m_doneButtonDip = D2D1::RectF(
            m_donePillBodyDip.right - 8.0f - kDoneBtnWidthDip,
            m_donePillBodyDip.top + (kDonePillHeightDip - kDoneBtnHeightDip) * 0.5f,
            m_donePillBodyDip.right - 8.0f,
            m_donePillBodyDip.top + (kDonePillHeightDip + kDoneBtnHeightDip) * 0.5f);

        std::memset(m_donePill.bits, 0, static_cast<size_t>(pxW) * static_cast<size_t>(pxH) * 4u);
        RECT bindRect{ 0, 0, pxW, pxH };
        if (FAILED(m_dcTarget->BindDC(m_donePill.memDc, &bindRect)))
        {
            return;
        }

        float const fScale = static_cast<float>(scale);

        auto drawPill = [&]() {
            m_dcTarget->BeginDraw();
            m_dcTarget->SetDpi(96.0f, 96.0f);
            m_dcTarget->SetTransform(D2D1::Matrix3x2F::Scale(fScale, fScale));
            m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

            float const pillRadius = kDonePillHeightDip * 0.5f;
            D2D1_ROUNDED_RECT pillShape = D2D1::RoundedRect(m_donePillBodyDip, pillRadius, pillRadius);

            // 1. 外部光学阴影（仅在胶囊外绘制）
            ComPtr<ID2D1RoundedRectangleGeometry> bodyGeom;
            ComPtr<ID2D1RectangleGeometry> canvasGeom;
            ComPtr<ID2D1PathGeometry> extMask;
            if (SUCCEEDED(m_d2dFactory->CreateRoundedRectangleGeometry(pillShape, &bodyGeom))
                && SUCCEEDED(m_d2dFactory->CreateRectangleGeometry(D2D1::RectF(0.0f, 0.0f, totalW, totalH), &canvasGeom))
                && SUCCEEDED(m_d2dFactory->CreatePathGeometry(&extMask)))
            {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(extMask->Open(&sink)))
                {
                    canvasGeom->CombineWithGeometry(bodyGeom.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get());
                    sink->Close();
                    ComPtr<ID2D1Layer> layer;
                    if (SUCCEEDED(m_dcTarget->CreateLayer(nullptr, &layer)))
                    {
                        m_dcTarget->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), extMask.Get()), layer.Get());
                        struct ShadowPass { float expand; float offsetY; float alpha; };
                        ShadowPass const passes[] = {
                            { 6.0f, 4.5f, 0.14f },
                            { 3.0f, 2.5f, 0.20f },
                        };
                        for (auto const& sp : passes)
                        {
                            D2D1_RECT_F sr = D2D1::RectF(
                                m_donePillBodyDip.left - sp.expand,
                                m_donePillBodyDip.top - sp.expand + sp.offsetY,
                                m_donePillBodyDip.right + sp.expand,
                                m_donePillBodyDip.bottom + sp.expand + sp.offsetY);
                            ComPtr<ID2D1SolidColorBrush> sb;
                            m_dcTarget->CreateSolidColorBrush(RgbaF(0, 0, 0, sp.alpha), &sb);
                            if (sb)
                            {
                                m_dcTarget->FillRoundedRectangle(
                                    D2D1::RoundedRect(sr, pillRadius + sp.expand * 0.5f, pillRadius + sp.expand * 0.5f),
                                    sb.Get());
                            }
                        }
                        m_dcTarget->PopLayer();
                    }
                }
            }

            // 2. 方案 C 熏黑曜石液态玻璃胶囊底 (#131518 @ 0.88) + 1.0 DIP 冰白柔边 (#ECFEFF @ 0.16) + 顶部内亮丝 (#FFFFFF @ 0.18)
            ComPtr<ID2D1SolidColorBrush> bgBrush;
            ComPtr<ID2D1SolidColorBrush> rimBrush;
            ComPtr<ID2D1SolidColorBrush> topSpecBrush;
            m_dcTarget->CreateSolidColorBrush(ColorObsidian(0.88f), &bgBrush);
            m_dcTarget->CreateSolidColorBrush(ColorThemeLine(ColorIceCore(0.16f), 0.16f), &rimBrush);
            m_dcTarget->CreateSolidColorBrush(ColorWhite(0.18f), &topSpecBrush);
            if (bgBrush) m_dcTarget->FillRoundedRectangle(pillShape, bgBrush.Get());
            if (rimBrush) m_dcTarget->DrawRoundedRectangle(pillShape, rimBrush.Get(), 1.0f);
            if (topSpecBrush)
            {
                m_dcTarget->DrawLine(
                    D2D1::Point2F(m_donePillBodyDip.left + pillRadius, m_donePillBodyDip.top + 1.25f),
                    D2D1::Point2F(m_donePillBodyDip.right - pillRadius, m_donePillBodyDip.top + 1.25f),
                    topSpecBrush.Get(),
                    1.0f);
            }

            // 3. 左侧双色图例微圆点（哑光赤陶 #A66B60 @ 0.85 + 冰川青 #5EEAD4）+ 引导文案 + 1×16 DIP 竖向分割线
            float const pillMidY = (m_donePillBodyDip.top + m_donePillBodyDip.bottom) * 0.5f;
            ComPtr<ID2D1SolidColorBrush> terracottaDotBrush;
            ComPtr<ID2D1SolidColorBrush> tealDotBrush;
            ComPtr<ID2D1SolidColorBrush> dividerBrush;
            m_dcTarget->CreateSolidColorBrush(ColorTerracotta(0.85f), &terracottaDotBrush);
            m_dcTarget->CreateSolidColorBrush(ColorGlacierBright(1.00f), &tealDotBrush);
            m_dcTarget->CreateSolidColorBrush(ColorThemeLine(ColorRulerInk(0.16f), 0.16f), &dividerBrush);

            if (terracottaDotBrush)
            {
                m_dcTarget->FillEllipse(
                    D2D1::Ellipse(D2D1::Point2F(m_donePillBodyDip.left + 17.0f, pillMidY), 3.0f, 3.0f),
                    terracottaDotBrush.Get());
            }
            if (tealDotBrush)
            {
                m_dcTarget->FillEllipse(
                    D2D1::Ellipse(D2D1::Point2F(m_donePillBodyDip.left + 27.0f, pillMidY), 3.0f, 3.0f),
                    tealDotBrush.Get());
            }

            float const dividerX = m_doneButtonDip.left - 11.0f;
            if (dividerBrush)
            {
                m_dcTarget->FillRectangle(
                    D2D1::RectF(dividerX, pillMidY - 8.0f, dividerX + 1.0f, pillMidY + 8.0f),
                    dividerBrush.Get());
            }

            float const labelLeft = m_donePillBodyDip.left + 38.0f;
            float const labelW = (std::max)(10.0f, dividerX - labelLeft - 8.0f);
            auto labelFmt = CreateTextFormat(m_dwriteFactory.Get(), 12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING);
            auto labelLayout = CreateTextLayout(
                m_dwriteFactory.Get(),
                labelFmt.Get(),
                L"可跨接缝 \u00B7 拖动滑块对齐",
                labelW,
                kDonePillHeightDip,
                /*tabular=*/false);
            ComPtr<ID2D1SolidColorBrush> labelBrush;
            m_dcTarget->CreateSolidColorBrush(ColorRulerInk(0.90f), &labelBrush);
            if (labelLayout && labelBrush)
            {
                m_dcTarget->DrawTextLayout(D2D1::Point2F(labelLeft, m_donePillBodyDip.top), labelLayout.Get(), labelBrush.Get());
            }

            // 4. 右侧「完成」胶囊按钮（68×28 DIP，常态冰白微透 / 悬停冰川青亮边）
            float const btnR = kDoneBtnHeightDip * 0.5f;
            D2D1_ROUNDED_RECT btnShape = D2D1::RoundedRect(m_doneButtonDip, btnR, btnR);
            ComPtr<ID2D1SolidColorBrush> btnFill;
            ComPtr<ID2D1SolidColorBrush> btnRim;
            ComPtr<ID2D1SolidColorBrush> btnTextBrush;
            if (m_donePressed)
            {
                m_dcTarget->CreateSolidColorBrush(ColorGlacierBright(0.32f), &btnFill);
                m_dcTarget->CreateSolidColorBrush(ColorGlacierBright(0.72f), &btnRim);
            }
            else if (m_doneHover)
            {
                m_dcTarget->CreateSolidColorBrush(ColorGlacierBright(0.24f), &btnFill);
                m_dcTarget->CreateSolidColorBrush(ColorGlacierBright(0.58f), &btnRim);
            }
            else
            {
                m_dcTarget->CreateSolidColorBrush(ColorIceCore(0.12f), &btnFill);
                m_dcTarget->CreateSolidColorBrush(ColorIceCore(0.22f), &btnRim);
            }
            m_dcTarget->CreateSolidColorBrush(ColorDoneBtnText(1.00f), &btnTextBrush);

            if (btnFill) m_dcTarget->FillRoundedRectangle(btnShape, btnFill.Get());
            if (btnRim) m_dcTarget->DrawRoundedRectangle(btnShape, btnRim.Get(), 1.0f);

            auto btnFmt = CreateTextFormat(m_dwriteFactory.Get(), 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
            auto btnLayout = CreateTextLayout(m_dwriteFactory.Get(), btnFmt.Get(), L"完成", kDoneBtnWidthDip, kDoneBtnHeightDip, false);
            if (btnLayout && btnTextBrush)
            {
                m_dcTarget->DrawTextLayout(
                    D2D1::Point2F(m_doneButtonDip.left, m_doneButtonDip.top),
                    btnLayout.Get(),
                    btnTextBrush.Get());
            }
        };

        drawPill();
        if (m_dcTarget->EndDraw() == D2DERR_RECREATE_TARGET)
        {
            m_dcTarget.Reset();
            if (EnsureGraphicsResources() && SUCCEEDED(m_dcTarget->BindDC(m_donePill.memDc, &bindRect)))
            {
                drawPill();
                m_dcTarget->EndDraw();
            }
        }

        if (PresentSurface(m_donePill, winX, winY, 255))
        {
            // 保证顶部「完成」轻浮层位于所有边带/辅助线之上
            SetWindowPos(m_donePill.hwnd, HWND_TOPMOST, winX, winY, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOREDRAW);
            m_donePillSnapshot = nextPillSnap;
            t_snapshotThemeEpoch[&m_donePillSnapshot] = currentThemeEpoch;
        }

        ScreenRectPx screenBtnRect{
            bodyLeft + static_cast<int>(std::lround((m_doneButtonDip.left - m_donePillBodyDip.left - 3.0f) * scale)),
            bodyTop + static_cast<int>(std::lround((m_doneButtonDip.top - m_donePillBodyDip.top - 3.0f) * scale)),
            bodyLeft + static_cast<int>(std::lround((m_doneButtonDip.right - m_donePillBodyDip.left + 3.0f) * scale)),
            bodyTop + static_cast<int>(std::lround((m_doneButtonDip.bottom - m_donePillBodyDip.top + 3.0f) * scale)),
        };
        PublishDonePillRects(screenBodyRect, screenBtnRect);
    }

    bool ScreenCalibrationOverlay::HitTestDonePillBody(int clientX, int clientY) const noexcept
    {
        double const s = (m_donePillScale > 0.1) ? m_donePillScale : 1.0;
        float const dx = static_cast<float>(clientX / s);
        float const dy = static_cast<float>(clientY / s);
        return dx >= m_donePillBodyDip.left && dx <= m_donePillBodyDip.right
            && dy >= m_donePillBodyDip.top && dy <= m_donePillBodyDip.bottom;
    }

    bool ScreenCalibrationOverlay::HitTestDoneButton(int clientX, int clientY) const noexcept
    {
        double const s = (m_donePillScale > 0.1) ? m_donePillScale : 1.0;
        float const dx = static_cast<float>(clientX / s);
        float const dy = static_cast<float>(clientY / s);
        return dx >= m_doneButtonDip.left - 3.0f && dx <= m_doneButtonDip.right + 3.0f
            && dy >= m_doneButtonDip.top - 3.0f && dy <= m_doneButtonDip.bottom + 3.0f;
    }

    LRESULT ScreenCalibrationOverlay::HandleDonePillMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg)
        {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_ERASEBKGND:
            return 1;

        case WM_NCHITTEST:
        {
            POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd, &pt);
            return HitTestDonePillBody(pt.x, pt.y) ? HTCLIENT : HTTRANSPARENT;
        }

        case WM_SETCURSOR:
        {
            if (LOWORD(lParam) == HTCLIENT)
            {
                POINT pt{};
                if (GetCursorPos(&pt) != FALSE)
                {
                    ScreenToClient(hwnd, &pt);
                    SetCursor(LoadCursorW(nullptr, HitTestDoneButton(pt.x, pt.y) ? IDC_HAND : IDC_ARROW));
                    return TRUE;
                }
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        case WM_MOUSEMOVE:
        {
            int const cx = GET_X_LPARAM(lParam);
            int const cy = GET_Y_LPARAM(lParam);
            if (!m_doneTrackingMouse)
            {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                m_doneTrackingMouse = true;
            }
            bool const inBtn = HitTestDoneButton(cx, cy);
            if (inBtn != m_doneHover)
            {
                m_doneHover = inBtn;
                if (m_activeScene.active && m_activeScene.isInitiator)
                {
                    RenderDonePillOnUiThread(m_activeScene);
                }
            }
            return 0;
        }

        case WM_MOUSELEAVE:
        {
            m_doneTrackingMouse = false;
            if (m_doneHover)
            {
                m_doneHover = false;
                if (m_activeScene.active && m_activeScene.isInitiator)
                {
                    RenderDonePillOnUiThread(m_activeScene);
                }
            }
            return 0;
        }

        case WM_LBUTTONDOWN:
        {
            int const cx = GET_X_LPARAM(lParam);
            int const cy = GET_Y_LPARAM(lParam);
            if (HitTestDoneButton(cx, cy))
            {
                m_donePressed = true;
                SetCapture(hwnd);
                if (m_activeScene.active && m_activeScene.isInitiator)
                {
                    RenderDonePillOnUiThread(m_activeScene);
                }
            }
            return 0;
        }

        case WM_LBUTTONUP:
        {
            int const cx = GET_X_LPARAM(lParam);
            int const cy = GET_Y_LPARAM(lParam);
            bool const wasPressed = m_donePressed;
            if (wasPressed)
            {
                m_donePressed = false;
                if (GetCapture() == hwnd)
                {
                    ReleaseCapture();
                }
                if (m_activeScene.active && m_activeScene.isInitiator)
                {
                    RenderDonePillOnUiThread(m_activeScene);
                }
            }
            if (wasPressed && HitTestDoneButton(cx, cy))
            {
                std::function<void()> cb;
                {
                    std::lock_guard<std::mutex> lk(m_mutex);
                    cb = m_onFinishClicked;
                }
                if (cb)
                {
                    cb();
                }
            }
            return 0;
        }

        case WM_CAPTURECHANGED:
        {
            if (m_donePressed)
            {
                m_donePressed = false;
                if (m_activeScene.active && m_activeScene.isInitiator)
                {
                    RenderDonePillOnUiThread(m_activeScene);
                }
            }
            return 0;
        }

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }
} // namespace Calibration

#else

namespace Calibration
{
    ScreenCalibrationOverlay::ScreenCalibrationOverlay() = default;
    ScreenCalibrationOverlay::~ScreenCalibrationOverlay() = default;

    void ScreenCalibrationOverlay::SetOnFinishClicked(std::function<void()> callback)
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_onFinishClicked = std::move(callback);
    }

    void ScreenCalibrationOverlay::SetThemeTokens(OverlayThemeTokens const&) {}

    void ScreenCalibrationOverlay::UpdateScene(OverlayScene scene)
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_pendingScene = std::move(scene);
    }

    void ScreenCalibrationOverlay::UpdateCursorMm(double, double, bool, bool) {}

    void ScreenCalibrationOverlay::Hide()
    {
        m_donePillVisibleAtomic.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lk(m_mutex);
        m_pendingScene.active = false;
    }

    void ScreenCalibrationOverlay::Stop()
    {
        Hide();
    }

    ScreenRectPx ScreenCalibrationOverlay::GetDonePillScreenRect() const noexcept
    {
        if (!m_donePillVisibleAtomic.load(std::memory_order_acquire))
        {
            return ScreenRectPx{};
        }
        return ScreenRectPx{
            m_donePillLeftAtomic.load(std::memory_order_relaxed),
            m_donePillTopAtomic.load(std::memory_order_relaxed),
            m_donePillRightAtomic.load(std::memory_order_relaxed),
            m_donePillBottomAtomic.load(std::memory_order_relaxed),
        };
    }

    bool ScreenCalibrationOverlay::HitTestDoneButtonScreenPx(int x, int y) const noexcept
    {
        ScreenRectPx const rect = GetDonePillScreenRect();
        return !rect.IsEmpty() && rect.Contains(x, y);
    }
} // namespace Calibration

#endif
