#!/usr/bin/env python3
"""从纯矢量 Windows 专属母版 Assets/Logo-Windows.png 生成 MiDisplay Windows 应用图标 windows/Assets/AppIcon.ico。

特性：
  - 零第三方依赖，纯 Python 标准库解码 1024×1024 纯矢量透明底 PNG，执行预乘 Alpha 可分离面积加权超采样缩放，并封装 PNG-in-ICO。
  - Windows 版专属「主客体焦距（方案 1）」构图（左高亮 Windows 方案 A 主屏 + 翡翠接缝辉光 + 右退隐 macOS 副屏），本身已按 Windows 11 饱满 90.6% 占比纯矢量排版，默认 1.0 无裁切封装。

用法：
  python3 windows/tools/make_icon.py [--source Assets/Logo-Windows.png] [--output windows/Assets/AppIcon.ico] [--crop-fraction 1.0]
"""

from __future__ import annotations

import argparse
import math
import os
import struct
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
DEFAULT_SOURCE = os.path.join(REPO_ROOT, "Assets", "Logo-Windows.png")
DEFAULT_OUTPUT = os.path.join(REPO_ROOT, "windows", "Assets", "AppIcon.ico")
SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]

# Assets/Logo-Windows.png 已按 Windows 11 饱满 90.6% 占比纯矢量排版，默认无需额外裁切（1.0）
DEFAULT_CROP_FRACTION = 1.0


def paeth_predictor(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def decode_png_rgba(path: str) -> tuple[int, int, bytearray]:
    """纯标准库解码非隔行 8-bit RGB/RGBA PNG，返回 (width, height, rgba_bytes)。"""
    with open(path, "rb") as f:
        data = f.read()

    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"不是有效的 PNG 文件: {path}")

    pos = 8
    width = height = bit_depth = color_type = interlace = 0
    idat_parts: list[bytes] = []

    while pos < len(data):
        length = struct.unpack(">I", data[pos : pos + 4])[0]
        chunk_type = data[pos + 4 : pos + 8]
        chunk_data = data[pos + 8 : pos + 8 + length]
        pos += 12 + length

        if chunk_type == b"IHDR":
            width, height, bit_depth, color_type, _comp, _filt, interlace = struct.unpack(
                ">IIBBBBB", chunk_data
            )
        elif chunk_type == b"IDAT":
            idat_parts.append(chunk_data)
        elif chunk_type == b"IEND":
            break

    if bit_depth != 8 or color_type not in (2, 6) or interlace != 0:
        raise ValueError(
            f"仅支持 8-bit 非隔行 RGB/RGBA PNG，当前: depth={bit_depth}, color_type={color_type}, interlace={interlace}"
        )

    bpp = 4 if color_type == 6 else 3
    stride = width * bpp
    raw = zlib.decompress(b"".join(idat_parts))

    recon = bytearray(height * stride)
    src_pos = 0
    for y in range(height):
        filt = raw[src_pos]
        src_pos += 1
        row_start = y * stride
        prev_start = (y - 1) * stride

        if filt == 0:  # None
            recon[row_start : row_start + stride] = raw[src_pos : src_pos + stride]
        elif filt == 1:  # Sub
            for i in range(stride):
                left = recon[row_start + i - bpp] if i >= bpp else 0
                recon[row_start + i] = (raw[src_pos + i] + left) & 0xFF
        elif filt == 2:  # Up
            for i in range(stride):
                up = recon[prev_start + i] if y > 0 else 0
                recon[row_start + i] = (raw[src_pos + i] + up) & 0xFF
        elif filt == 3:  # Average
            for i in range(stride):
                left = recon[row_start + i - bpp] if i >= bpp else 0
                up = recon[prev_start + i] if y > 0 else 0
                recon[row_start + i] = (raw[src_pos + i] + ((left + up) >> 1)) & 0xFF
        elif filt == 4:  # Paeth
            for i in range(stride):
                left = recon[row_start + i - bpp] if i >= bpp else 0
                up = recon[prev_start + i] if y > 0 else 0
                up_left = recon[prev_start + i - bpp] if (y > 0 and i >= bpp) else 0
                recon[row_start + i] = (raw[src_pos + i] + paeth_predictor(left, up, up_left)) & 0xFF
        else:
            raise ValueError(f"不支持的 PNG 滤镜类型: {filt}")
        src_pos += stride

    if color_type == 6:
        return width, height, recon

    rgba = bytearray(width * height * 4)
    j = 0
    for i in range(0, len(recon), 3):
        rgba[j] = recon[i]
        rgba[j + 1] = recon[i + 1]
        rgba[j + 2] = recon[i + 2]
        rgba[j + 3] = 255
        j += 4
    return width, height, rgba


def to_premultiplied_float(width: int, height: int, rgba: bytearray) -> list[float]:
    """将 RGBA8 转为预乘浮点 [r*a, g*a, b*a, a]，避免缩放边缘产生黑/白边。"""
    n = width * height
    out = [0.0] * (n * 4)
    inv255 = 1.0 / 255.0
    for i in range(0, n * 4, 4):
        a = rgba[i + 3] * inv255
        out[i] = rgba[i] * inv255 * a
        out[i + 1] = rgba[i + 1] * inv255 * a
        out[i + 2] = rgba[i + 2] * inv255 * a
        out[i + 3] = a
    return out


def build_area_weights(
    src_len: int, dst_len: int, crop_start: float, crop_span: float
) -> list[list[tuple[int, float]]]:
    """构建 1D 精确面积加权盒式采样权重表（支持任意浮点裁剪窗口）。"""
    step = crop_span / dst_len
    table: list[list[tuple[int, float]]] = []
    for d in range(dst_len):
        s0 = crop_start + d * step
        s1 = s0 + step
        i0 = max(0, int(math.floor(s0)))
        i1 = min(src_len - 1, int(math.ceil(s1)) - 1)
        weights: list[tuple[int, float]] = []
        total = 0.0
        for i in range(i0, i1 + 1):
            lo = max(s0, float(i))
            hi = min(s1, float(i + 1))
            w = hi - lo
            if w > 0.0:
                weights.append((i, w))
                total += w
        if total > 0.0:
            inv = 1.0 / total
            weights = [(i, w * inv) for i, w in weights]
        table.append(weights)
    return table


def resample_premultiplied(
    src_f: list[float],
    src_w: int,
    src_h: int,
    dst_size: int,
    crop_fraction: float = DEFAULT_CROP_FRACTION,
) -> bytes:
    """可分离两阶段面积加权超采样缩放，输出非预乘 RGBA8 字节流。"""
    crop_w = src_w * crop_fraction
    crop_h = src_h * crop_fraction
    crop_x0 = (src_w - crop_w) * 0.5
    crop_y0 = (src_h - crop_h) * 0.5

    wx = build_area_weights(src_w, dst_size, crop_x0, crop_w)
    wy = build_area_weights(src_h, dst_size, crop_y0, crop_h)

    # 仅处理垂直窗口覆盖到的源行
    y_min = max(0, int(math.floor(crop_y0)))
    y_max = min(src_h - 1, int(math.ceil(crop_y0 + crop_h)) - 1)
    tmp_h = y_max - y_min + 1
    tmp = [0.0] * (tmp_h * dst_size * 4)

    # Pass 1: 水平缩放
    for sy in range(y_min, y_max + 1):
        src_row = sy * src_w * 4
        tmp_row = (sy - y_min) * dst_size * 4
        for dx, weights in enumerate(wx):
            r = g = b = a = 0.0
            for sx, w in weights:
                idx = src_row + sx * 4
                r += src_f[idx] * w
                g += src_f[idx + 1] * w
                b += src_f[idx + 2] * w
                a += src_f[idx + 3] * w
            t_idx = tmp_row + dx * 4
            tmp[t_idx] = r
            tmp[t_idx + 1] = g
            tmp[t_idx + 2] = b
            tmp[t_idx + 3] = a

    # Pass 2: 垂直缩放并反预乘输出 RGBA8
    out = bytearray(dst_size * dst_size * 4)
    for dy, weights in enumerate(wy):
        out_row = dy * dst_size * 4
        for dx in range(dst_size):
            r = g = b = a = 0.0
            dx4 = dx * 4
            for sy, w in weights:
                t_idx = (sy - y_min) * dst_size * 4 + dx4
                r += tmp[t_idx] * w
                g += tmp[t_idx + 1] * w
                b += tmp[t_idx + 2] * w
                a += tmp[t_idx + 3] * w

            o_idx = out_row + dx4
            if a > 1e-6:
                inv_a = 255.0 / a
                rr = int(r * inv_a + 0.5)
                gg = int(g * inv_a + 0.5)
                bb = int(b * inv_a + 0.5)
                aa = int(a * 255.0 + 0.5)
                out[o_idx] = 255 if rr > 255 else (0 if rr < 0 else rr)
                out[o_idx + 1] = 255 if gg > 255 else (0 if gg < 0 else gg)
                out[o_idx + 2] = 255 if bb > 255 else (0 if bb < 0 else bb)
                out[o_idx + 3] = 255 if aa > 255 else (0 if aa < 0 else aa)
            else:
                out[o_idx] = 0
                out[o_idx + 1] = 0
                out[o_idx + 2] = 0
                out[o_idx + 3] = 0

    return bytes(out)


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

    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "wb") as f:
        f.write(header)
        f.write(directory)
        f.write(payload)


def main() -> None:
    parser = argparse.ArgumentParser(
        description="从纯矢量母版 Assets/Logo-Windows.png 生成 Windows 多尺寸透明 PNG-in-ICO 应用图标"
    )
    parser.add_argument("--source", default=DEFAULT_SOURCE, help="源透明底 PNG 路径（默认 Assets/Logo-Windows.png）")
    parser.add_argument("--output", default=DEFAULT_OUTPUT, help="输出 ICO 路径（默认 windows/Assets/AppIcon.ico）")
    parser.add_argument(
        "--crop-fraction",
        type=float,
        default=DEFAULT_CROP_FRACTION,
        help="居中裁切窗口占比（默认 1.0，直出 Windows 专属母版；若手动传入 macOS 824/1024 母版可传 0.8843）",
    )
    args = parser.parse_args()

    crop_fraction = max(0.5, min(1.0, args.crop_fraction))
    src_w, src_h, rgba = decode_png_rgba(args.source)
    src_f = to_premultiplied_float(src_w, src_h, rgba)

    frames: list[tuple[int, bytes]] = []
    for sz in SIZES:
        scaled_rgba = resample_premultiplied(src_f, src_w, src_h, sz, crop_fraction=crop_fraction)
        frames.append((sz, encode_png_rgba(sz, sz, scaled_rgba)))

    write_ico(args.output, frames)
    print(
        f"✅ 已生成 {os.path.normpath(args.output)}"
        f"（源：{os.path.basename(args.source)} {src_w}×{src_h}，含 {len(frames)} 组尺寸："
        f"{', '.join(str(s) for s in SIZES)}）"
    )


if __name__ == "__main__":
    main()
