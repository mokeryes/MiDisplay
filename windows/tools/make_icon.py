#!/usr/bin/env python3
"""生成 MiDisplay Windows 应用图标 windows/Assets/AppIcon.ico（零第三方依赖，纯 Python 标准库 PNG-in-ICO）。

设计主题：小米活力橙（#FF6900 / #FF9500）× 澎湃 HyperOS 电光蓝青（#1664FF / #00D4FF）流体光感悬浮显示器。
用法：python3 windows/tools/make_icon.py
"""

from __future__ import annotations

import math
import os
import struct
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
OUTPUT = os.path.join(HERE, "..", "Assets", "AppIcon.ico")
SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]


def clamp(v: float, lo: float = 0.0, hi: float = 1.0) -> float:
    return lo if v < lo else (hi if v > hi else v)


def smoothstep(edge0: float, edge1: float, x: float) -> float:
    t = clamp((x - edge0) / (edge1 - edge0))
    return t * t * (3.0 - 2.0 * t)


def lerp(a: float, b: float, t: float) -> float:
    return a + (b - a) * t


def blend_over(
    dst_r: float, dst_g: float, dst_b: float, dst_a: float,
    src_r: float, src_g: float, src_b: float, src_a: float,
) -> tuple[float, float, float, float]:
    """Porter-Duff source-over compositing in non-premultiplied 0..1 RGBA."""
    if src_a <= 0.0:
        return dst_r, dst_g, dst_b, dst_a
    out_a = src_a + dst_a * (1.0 - src_a)
    if out_a <= 1e-6:
        return 0.0, 0.0, 0.0, 0.0
    inv = 1.0 / out_a
    k = dst_a * (1.0 - src_a)
    return (
        (src_r * src_a + dst_r * k) * inv,
        (src_g * src_a + dst_g * k) * inv,
        (src_b * src_a + dst_b * k) * inv,
        out_a,
    )


def sdf_rounded_box(px: float, py: float, cx: float, cy: float, hx: float, hy: float, r: float) -> float:
    """Signed distance to an axis-aligned rounded box (negative inside)."""
    qx = abs(px - cx) - (hx - r)
    qy = abs(py - cy) - (hy - r)
    outside = math.hypot(max(qx, 0.0), max(qy, 0.0))
    inside = min(max(qx, qy), 0.0)
    return outside + inside - r


def sdf_squircle(px: float, py: float, cx: float, cy: float, h: float, n: float = 4.9) -> float:
    """Smooth continuous-curvature squircle approximation in normalized coordinates."""
    dx = abs(px - cx) / h
    dy = abs(py - cy) / h
    # Approximate Euclidean distance via gradient scaling of L_n norm
    ln = (dx ** n + dy ** n) ** (1.0 / n)
    return (ln - 1.0) * h


def sdf_trapezoid(
    px: float, py: float, cx: float, y_top: float, y_bot: float, half_top: float, half_bot: float
) -> float:
    """Signed distance to a vertical symmetric trapezoid (y grows downward)."""
    if py < y_top:
        dx = max(abs(px - cx) - half_top, 0.0)
        return math.hypot(dx, y_top - py)
    if py > y_bot:
        dx = max(abs(px - cx) - half_bot, 0.0)
        return math.hypot(dx, py - y_bot)
    t = (py - y_top) / max(y_bot - y_top, 1e-6)
    half_w = lerp(half_top, half_bot, t)
    d_side = abs(px - cx) - half_w
    d_vert = max(y_top - py, py - y_bot)
    if d_side < 0.0:
        return max(d_side, d_vert)
    return d_side


def gradient_stops(t: float, stops: list[tuple[float, tuple[float, float, float]]]) -> tuple[float, float, float]:
    t = clamp(t)
    for i in range(len(stops) - 1):
        t0, c0 = stops[i]
        t1, c1 = stops[i + 1]
        if t <= t1:
            u = (t - t0) / max(t1 - t0, 1e-6)
            return (lerp(c0[0], c1[0], u), lerp(c0[1], c1[1], u), lerp(c0[2], c1[2], u))
    return stops[-1][1]


def radial_glow(
    px: float, py: float, cx: float, cy: float, radius: float,
    stops: list[tuple[float, tuple[float, float, float, float]]],
) -> tuple[float, float, float, float]:
    d = math.hypot(px - cx, py - cy) / radius
    if d >= 1.0:
        return 0.0, 0.0, 0.0, 0.0
    for i in range(len(stops) - 1):
        t0, c0 = stops[i]
        t1, c1 = stops[i + 1]
        if d <= t1:
            u = (d - t0) / max(t1 - t0, 1e-6)
            return (
                lerp(c0[0], c1[0], u),
                lerp(c0[1], c1[1], u),
                lerp(c0[2], c1[2], u),
                lerp(c0[3], c1[3], u),
            )
    return 0.0, 0.0, 0.0, 0.0


def render_icon_rgba(size: int) -> bytes:
    """Render a crisp anti-aliased RGBA icon of `size x size` in normalized [0, 1] space."""
    aa = 1.25 / size
    buf = bytearray(size * size * 4)

    # Color palettes (0..1 RGB)
    base_stops = [
        (0.00, (24 / 255, 54 / 255, 118 / 255)),
        (0.36, (17 / 255, 36 / 255, 78 / 255)),
        (0.72, (12 / 255, 23 / 255, 50 / 255)),
        (1.00, (9 / 255, 19 / 255, 38 / 255)),
    ]
    hyper_blue_glow = [
        (0.00, (0 / 255, 212 / 255, 255 / 255, 0.64)),
        (0.38, (22 / 255, 100 / 255, 255 / 255, 0.58)),
        (0.72, (27 / 255, 77 / 255, 255 / 255, 0.20)),
        (1.00, (22 / 255, 100 / 255, 255 / 255, 0.0)),
    ]
    mi_orange_glow = [
        (0.00, (255 / 255, 149 / 255, 0 / 255, 0.90)),
        (0.36, (255 / 255, 105 / 255, 0 / 255, 0.78)),
        (0.68, (235 / 255, 76 / 255, 12 / 255, 0.28)),
        (1.00, (255 / 255, 105 / 255, 0 / 255, 0.0)),
    ]
    scr_blue_glow = [
        (0.00, (0 / 255, 212 / 255, 255 / 255, 0.82)),
        (0.46, (22 / 255, 100 / 255, 255 / 255, 0.56)),
        (1.00, (22 / 255, 100 / 255, 255 / 255, 0.0)),
    ]
    scr_orange_glow = [
        (0.00, (255 / 255, 158 / 255, 44 / 255, 0.88)),
        (0.44, (255 / 255, 105 / 255, 0 / 255, 0.66)),
        (1.00, (255 / 255, 105 / 255, 0 / 255, 0.0)),
    ]
    bar_stops = [
        (0.00, (0 / 255, 224 / 255, 255 / 255)),
        (0.30, (28 / 255, 128 / 255, 255 / 255)),
        (0.54, (130 / 255, 108 / 255, 255 / 255)),
        (0.80, (255 / 255, 105 / 255, 0 / 255)),
        (1.00, (255 / 255, 168 / 255, 38 / 255)),
    ]

    # Geometry in normalized [0, 1] space (Windows icons fill slightly more canvas than macOS: ~90%)
    tile_h = 0.455
    tile_r = 0.205
    # Monitor centered slightly upper to balance stand
    mon_cx, mon_cy = 0.50, 0.435
    mon_hx, mon_hy = 0.315, 0.205
    mon_r = 0.064
    bezel_w = max(0.028, 1.5 / size)
    scr_hx = mon_hx - bezel_w
    scr_hy = mon_hy - bezel_w
    scr_r = max(0.02, mon_r - bezel_w * 0.72)

    # Stand
    neck_top = mon_cy + mon_hy - bezel_w * 0.25
    base_cy = 0.745
    base_hy = max(0.023, 0.9 / size)
    base_hx = 0.155

    # Slider control track inside screen
    track_hx = scr_hx * 0.66
    track_hy = max(0.036, scr_hy * 0.195)
    fill_frac = 0.72
    fill_x0 = mon_cx - track_hx
    fill_x1 = fill_x0 + (2.0 * track_hx) * fill_frac
    fill_cx = 0.5 * (fill_x0 + fill_x1)
    fill_hx = 0.5 * (fill_x1 - fill_x0)
    knob_cx = fill_x1 - track_hy * 0.85
    knob_r = track_hy * 1.44
    dot_r = knob_r * 0.35

    inv_size = 1.0 / size
    idx = 0
    for y in range(size):
        py = (y + 0.5) * inv_size
        for x in range(size):
            px = (x + 0.5) * inv_size

            r, g, b, a = 0.0, 0.0, 0.0, 0.0

            # 1. Soft outer drop shadow under rounded tile
            d_shadow = sdf_rounded_box(px, py, 0.5, 0.516, tile_h, tile_h, tile_r)
            if d_shadow < 0.055:
                sa = (1.0 - smoothstep(-0.01, 0.052, d_shadow)) * 0.36
                r, g, b, a = blend_over(r, g, b, a, 5 / 255, 12 / 255, 32 / 255, sa)

            # 2. Squircle-like rounded tile
            d_tile = sdf_rounded_box(px, py, 0.5, 0.5, tile_h, tile_h, tile_r)
            tile_cov = clamp(0.5 - d_tile / aa)
            if tile_cov > 0.0:
                # Base cosmic HyperOS blue gradient
                grad_t = clamp((py - 0.045) * 0.92 + (px - 0.35) * 0.18)
                tr, tg, tb = gradient_stops(grad_t, base_stops)
                ta = 1.0

                # Upper-left HyperOS electric blue-cyan glow
                gr, gg, gb, ga = radial_glow(px, py, 0.25, 0.24, 0.74, hyper_blue_glow)
                tr, tg, tb, ta = blend_over(tr, tg, tb, ta, gr, gg, gb, ga)

                # Lower-right Xiaomi energetic orange glow
                gr, gg, gb, ga = radial_glow(px, py, 0.78, 0.75, 0.72, mi_orange_glow)
                tr, tg, tb, ta = blend_over(tr, tg, tb, ta, gr, gg, gb, ga)

                # Top soft glass sheen
                if py < 0.52:
                    sheen_a = (1.0 - smoothstep(0.05, 0.50, py)) * 0.18
                    tr, tg, tb, ta = blend_over(tr, tg, tb, ta, 1.0, 1.0, 1.0, sheen_a)

                # Inner glass rim highlight
                rim_band = 1.0 - smoothstep(0.0, max(0.014, 1.2 / size), abs(d_tile + 0.008))
                if rim_band > 0.0:
                    rim_t = clamp((px + py) * 0.5)
                    rim_r = lerp(1.0, 1.0, rim_t)
                    rim_g = lerp(1.0, 0.75, rim_t)
                    rim_b = lerp(1.0, 0.52, rim_t)
                    rim_a = rim_band * lerp(0.42, 0.24, rim_t)
                    tr, tg, tb, ta = blend_over(tr, tg, tb, ta, rim_r, rim_g, rim_b, rim_a)

                # 3. Monitor & stand shadow
                d_mon_sh = sdf_rounded_box(px, py, mon_cx, mon_cy + 0.018, mon_hx, mon_hy, mon_r)
                if d_mon_sh < 0.045:
                    msa = (1.0 - smoothstep(-0.008, 0.044, d_mon_sh)) * 0.45
                    tr, tg, tb, ta = blend_over(tr, tg, tb, ta, 3 / 255, 8 / 255, 24 / 255, msa)

                d_base_sh = sdf_rounded_box(px, py, mon_cx, base_cy + 0.014, base_hx, base_hy, base_hy)
                if d_base_sh < 0.032:
                    bsa = (1.0 - smoothstep(-0.006, 0.032, d_base_sh)) * 0.42
                    tr, tg, tb, ta = blend_over(tr, tg, tb, ta, 3 / 255, 8 / 255, 24 / 255, bsa)

                # 4. Stand neck & base pill
                d_neck = sdf_trapezoid(px, py, mon_cx, neck_top, base_cy, 0.028, 0.038)
                neck_cov = clamp(0.5 - d_neck / aa)
                if neck_cov > 0.0:
                    nt = clamp((px - (mon_cx - 0.038)) / 0.076)
                    nr = lerp(0.80, 0.96, 1.0 - abs(nt - 0.48) * 1.6)
                    ng = lerp(0.85, 0.98, 1.0 - abs(nt - 0.48) * 1.6)
                    nb = lerp(0.93, 1.00, 1.0 - abs(nt - 0.48) * 1.6)
                    tr, tg, tb, ta = blend_over(tr, tg, tb, ta, nr, ng, nb, neck_cov * 0.96)

                d_base = sdf_rounded_box(px, py, mon_cx, base_cy, base_hx, base_hy, base_hy)
                base_cov = clamp(0.5 - d_base / aa)
                if base_cov > 0.0:
                    bt = clamp((py - (base_cy - base_hy)) / max(2.0 * base_hy, 1e-6))
                    br = lerp(1.0, 0.74, bt)
                    bg = lerp(1.0, 0.80, bt)
                    bb = lerp(1.0, 0.90, bt)
                    tr, tg, tb, ta = blend_over(tr, tg, tb, ta, br, bg, bb, base_cov * 0.98)

                # 5. Monitor bezel & interior screen
                d_mon = sdf_rounded_box(px, py, mon_cx, mon_cy, mon_hx, mon_hy, mon_r)
                mon_cov = clamp(0.5 - d_mon / aa)
                if mon_cov > 0.0:
                    # Metallic bright silver-white bezel
                    bz_t = clamp((px - (mon_cx - mon_hx)) / (2.0 * mon_hx) * 0.5 + (py - (mon_cy - mon_hy)) / (2.0 * mon_hy) * 0.5)
                    bz_r = lerp(1.00, 0.96, bz_t)
                    bz_g = lerp(1.00, 0.90, bz_t)
                    bz_b = lerp(1.00, 0.84, bz_t)
                    tr, tg, tb, ta = blend_over(tr, tg, tb, ta, bz_r, bz_g, bz_b, mon_cov)

                    # Screen interior
                    d_scr = sdf_rounded_box(px, py, mon_cx, mon_cy, scr_hx, scr_hy, scr_r)
                    scr_cov = clamp(0.5 - d_scr / aa)
                    if scr_cov > 0.0:
                        st = clamp((py - (mon_cy - scr_hy)) / (2.0 * scr_hy))
                        sr = lerp(15 / 255, 8 / 255, st)
                        sg = lerp(27 / 255, 13 / 255, st)
                        sb = lerp(54 / 255, 26 / 255, st)
                        sa_ = 1.0

                        # Screen HyperOS cyan-blue glow (top-left)
                        gr, gg, gb, ga = radial_glow(
                            px, py,
                            mon_cx - scr_hx * 0.56, mon_cy - scr_hy * 0.48,
                            scr_hx * 1.32, scr_blue_glow,
                        )
                        sr, sg, sb, sa_ = blend_over(sr, sg, sb, sa_, gr, gg, gb, ga)

                        # Screen Xiaomi orange glow (bottom-right)
                        gr, gg, gb, ga = radial_glow(
                            px, py,
                            mon_cx + scr_hx * 0.58, mon_cy + scr_hy * 0.44,
                            scr_hx * 1.28, scr_orange_glow,
                        )
                        sr, sg, sb, sa_ = blend_over(sr, sg, sb, sa_, gr, gg, gb, ga)

                        # Soft flowing S-wave aurora ribbon inside screen
                        nx = (px - (mon_cx - scr_hx)) / (2.0 * scr_hx)
                        wave_y = mon_cy + scr_hy * (0.12 - 0.36 * math.sin((nx - 0.15) * math.pi))
                        band_dist = abs(py - wave_y) / (scr_hy * 0.42)
                        if band_dist < 1.0:
                            wave_a = (1.0 - band_dist * band_dist) * 0.28
                            wr, wg, wb = gradient_stops(nx, bar_stops)
                            sr, sg, sb, sa_ = blend_over(sr, sg, sb, sa_, wr, wg, wb, wave_a)

                        # Subtle diagonal screen glass sheen
                        if (px - (mon_cx - scr_hx)) * 0.7 + (py - (mon_cy - scr_hy)) * 0.55 < scr_hx * 0.72:
                            sr, sg, sb, sa_ = blend_over(sr, sg, sb, sa_, 1.0, 1.0, 1.0, 0.08)

                        # Slider track groove
                        d_track = sdf_rounded_box(px, py, mon_cx, mon_cy, track_hx, track_hy, track_hy)
                        track_cov = clamp(0.5 - d_track / aa)
                        if track_cov > 0.0:
                            sr, sg, sb, sa_ = blend_over(sr, sg, sb, sa_, 1.0, 1.0, 1.0, track_cov * 0.22)

                        # Slider energy fill glow + gradient bar
                        d_fill = sdf_rounded_box(px, py, fill_cx, mon_cy, fill_hx, track_hy, track_hy)
                        if d_fill < 0.025:
                            fg_a = (1.0 - smoothstep(0.0, 0.025, max(d_fill, 0.0))) * 0.42
                            sr, sg, sb, sa_ = blend_over(sr, sg, sb, sa_, 1.0, 0.48, 0.08, fg_a)
                        fill_cov = clamp(0.5 - d_fill / aa)
                        if fill_cov > 0.0:
                            ft = clamp((px - fill_x0) / max(fill_x1 - fill_x0, 1e-6))
                            fr, fg_, fb = gradient_stops(ft, bar_stops)
                            sr, sg, sb, sa_ = blend_over(sr, sg, sb, sa_, fr, fg_, fb, fill_cov)

                        # Subtle track border
                        if size >= 32:
                            t_rim = 1.0 - smoothstep(0.0, max(0.005, 0.85 / size), abs(d_track))
                            if t_rim > 0.0:
                                sr, sg, sb, sa_ = blend_over(sr, sg, sb, sa_, 1.0, 1.0, 1.0, t_rim * 0.30)

                        # Specular white control knob + shadow
                        d_knob_sh = math.hypot(px - knob_cx, py - (mon_cy + 0.008)) - knob_r
                        if d_knob_sh < 0.02:
                            ks_a = (1.0 - smoothstep(-0.004, 0.02, d_knob_sh)) * 0.40
                            sr, sg, sb, sa_ = blend_over(sr, sg, sb, sa_, 10 / 255, 20 / 255, 48 / 255, ks_a)

                        d_knob = math.hypot(px - knob_cx, py - mon_cy) - knob_r
                        knob_cov = clamp(0.5 - d_knob / aa)
                        if knob_cov > 0.0:
                            sr, sg, sb, sa_ = blend_over(sr, sg, sb, sa_, 1.0, 1.0, 1.0, knob_cov)

                        if size >= 48:
                            d_dot = math.hypot(px - knob_cx, py - mon_cy) - dot_r
                            dot_cov = clamp(0.5 - d_dot / aa)
                            if dot_cov > 0.0:
                                sr, sg, sb, sa_ = blend_over(sr, sg, sb, sa_, 1.0, 105 / 255, 0.0, dot_cov * 0.94)

                        tr, tg, tb, ta = blend_over(tr, tg, tb, ta, sr, sg, sb, scr_cov)

                r, g, b, a = blend_over(r, g, b, a, tr, tg, tb, tile_cov)

            buf[idx] = int(clamp(r) * 255.0 + 0.5)
            buf[idx + 1] = int(clamp(g) * 255.0 + 0.5)
            buf[idx + 2] = int(clamp(b) * 255.0 + 0.5)
            buf[idx + 3] = int(clamp(a) * 255.0 + 0.5)
            idx += 4

    return bytes(buf)


def png_chunk(chunk_type: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(chunk_type + data) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + chunk_type + data + struct.pack(">I", crc)


def encode_png_rgba(width: int, height: int, rgba: bytes) -> bytes:
    stride = width * 4
    raw = bytearray()
    for y in range(height):
        raw.append(0)  # Filter type 0 (None)
        start = y * stride
        raw.extend(rgba[start : start + stride])
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=9)
    return (
        b"\x89PNG\r\n\x1a\n"
        + png_chunk(b"IHDR", ihdr)
        + png_chunk(b"IDAT", idat)
        + png_chunk(b"IEND", b"")
    )


def write_ico(path: str, frames: list[tuple[int, bytes]]) -> None:
    count = len(frames)
    header = struct.pack("<HHH", 0, 1, count)
    offset = 6 + 16 * count
    directory = bytearray()
    payload = bytearray()
    for sz, png_bytes in frames:
        dim = 0 if sz >= 256 else sz
        directory.extend(
            struct.pack("<BBBBHHII", dim, dim, 0, 0, 1, 32, len(png_bytes), offset)
        )
        payload.extend(png_bytes)
        offset += len(png_bytes)

    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(header)
        f.write(directory)
        f.write(payload)


def main() -> None:
    frames: list[tuple[int, bytes]] = []
    for sz in SIZES:
        rgba = render_icon_rgba(sz)
        frames.append((sz, encode_png_rgba(sz, sz, rgba)))
    write_ico(OUTPUT, frames)
    print(f"✅ 已生成 {os.path.normpath(OUTPUT)}（含 {len(frames)} 组尺寸：{', '.join(str(s) for s in SIZES)}）")


if __name__ == "__main__":
    main()
