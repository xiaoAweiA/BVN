"""SWF 静态图形烘焙 → 可直接 GPU 绘制的资源包（gfx pack）。

输入：原始 SWF 文件字节（只读）。
输出（二进制/JSON）：
  gfxpack_<id>.json  索引：纹理清单、符号显示树（每帧 placement，支持嵌套 sprite）
  gfxpack_<id>/tex_*.png  每个 Shape/位图 烘焙出的 RGBA 纹理

策略（与旧引擎的 getBounds + 显示列表一致的最小正确实现）：
  - 每个 DefineShape：解析填充/路径/边（swf_gfx.parse_shape），按样式汇总有向边，
    使用偶奇或非零环绕规则光栅化；支持位图、纯色和渐变填充，输出 RGBA8 纹理。
  - 每个位图 tag：lossless2 直接解码成分辨率；JPEG2/3 通过 Windows WIC 解码成 RGBA。
  - 每个 DefineSprite：记录帧数、帧标签、每帧显示列表 placement（depth/char/matrix/name）。
  - 角色变体：顶层 startFrame 的 `mc` placement → 根 sprite id + 父矩阵。
  - 面板/地图 SWF：顶层帧 + 顶层放置（以 SymbolClass 或形状/精灵类）。

不执行 AS3、不改写原 SWF；可在首次导入时生成并缓存（sha256 作为缓存 key）。
"""
from __future__ import annotations

import hashlib
import json
import math
import operator
import os
import struct
import sys
import time
import zlib
from contextlib import contextmanager
from contextvars import ContextVar
from dataclasses import dataclass
from typing import Optional


from compiler import ROOT
from compiler.assets.stroke import paint_stroke
from compiler.assets.bitmap_bake import color_span, decode_image, gradient_span, span_sampler
from compiler.assets.swf_model import Reader, SwfDoc, decompress_swf, parse_swf
from compiler.assets.swf_gfx import (parse_shape, parse_bitmap_tag_lenient, jpeg_alpha_pixels, indexed_bitmap,
                     GfxError, ShapeDef, FillStyle)


# ---------------------------------------------------------------------------
# 在静态导入阶段将 SWF 图形光栅化
# ---------------------------------------------------------------------------

class Raster:
    def __init__(self, bounds: tuple, scale: int = 1):
        bx, by, bw, bh = bounds
        self.bx = bx
        self.by = by
        self.w = max(1, int(bw * scale + 0.999) or 1)
        self.h = max(1, int(bh * scale + 0.999) or 1)
        self.scale = scale
        self.buf = bytearray(self.w * self.h * 4)

    def to_px(self, x: float, y: float) -> tuple[float, float]:
        return ((x - self.bx) * self.scale, (y - self.by) * self.scale)

    def blend(self, x: int, y: int, rgba: int) -> None:
        if x < 0 or y < 0 or x >= self.w or y >= self.h:
            return
        a = (rgba >> 24) & 0xFF
        if a == 0:
            return
        i = (y * self.w + x) * 4
        o = self.buf
        # RGBA 纹理：源是 RGBA (packed 0xAARRGGBB)
        sr = (rgba >> 16) & 0xFF
        sg = (rgba >> 8) & 0xFF
        sb = rgba & 0xFF
        if a == 255:
            o[i] = sr; o[i + 1] = sg; o[i + 2] = sb; o[i + 3] = 255
        else:
            da = o[i + 3]
            na = a + (da * (255 - a)) // 255
            o[i] = (sr * a + o[i] * da * (255 - a) // 255) // max(1, na)
            o[i + 1] = (sg * a + o[i + 1] * da * (255 - a) // 255) // max(1, na)
            o[i + 2] = (sb * a + o[i + 2] * da * (255 - a) // 255) // max(1, na)
            o[i + 3] = na


def _flatten_edges(paths: list) -> list:
    """把 ('M',x,y)/('L',x,y)/('Q',cx,cy,ax,ay) 转换成折线子路径（二次曲线 8 段细分）。"""
    subs = []
    cur = None
    for p in paths:
        fills = [p.fill0, p.fill1]
        lines = p.line
        pts = []
        for e in p.edges:
            k = e[0]
            if k == "M":
                if len(pts) > 1:
                    subs.append((pts, fills, lines))
                pts = [(e[1], e[2])]
                x, y = e[1], e[2]
            elif k == "L":
                pts.append((e[1], e[2]))
                x, y = e[1], e[2]
            elif k == "Q":
                x0, y0 = pts[-1] if pts else (0.0, 0.0)
                cx, cy, ax, ay = e[1], e[2], e[3], e[4]
                for i in range(1, 9):
                    t = i / 8.0
                    mt = 1 - t
                    px = mt * mt * x0 + 2 * mt * t * cx + t * t * ax
                    py = mt * mt * y0 + 2 * mt * t * cy + t * t * ay
                    pts.append((px, py))
                x, y = ax, ay
        if len(pts) > 1:
            subs.append((pts, fills, lines))
    return subs


def _fill_scanline(buf: bytearray, w: int, h: int, poly: list, color: int = None,
                   sampler=None) -> None:
    """Fill a closed polygon, e.g. the quadrilateral representing a stroke."""
    _fill_edges(buf, w, h, list(zip(poly, poly[1:] + poly[:1])), color, sampler)


def _fill_edges(buf: bytearray, w: int, h: int, edges: list, color: int = None,
                sampler=None, non_zero: bool = False) -> None:
    """Scan all directed edges of one SWF fill together, including holes."""
    segments = []
    y0, y1 = h, 0
    for (x0, ya), (x1, yb) in edges:
        # A shared endpoint belongs to one segment only (top inclusive).
        first = max(0, math.ceil(min(ya, yb) - .5))
        end = min(h, math.ceil(max(ya, yb) - .5))
        if first >= end:
            continue
        y0, y1 = min(y0, first), max(y1, end)
        segments.append((first, end, x0, ya, (x1-x0) / (yb-ya), 1 if ya < yb else -1))
    span = color_span(color) if sampler is None else getattr(sampler, "span", None)
    for y in range(y0, y1):
        xs = sorted((x + (y + .5 - ya) * slope, direction)
                    for first, end, x, ya, slope, direction in segments if first <= y < end)
        winding = 0
        for edge_x, direction in xs:
            if not winding:
                xa = max(0, math.ceil(edge_x - .5))
            winding = winding + direction if non_zero else 1 - winding
            if winding:
                continue
            xb = min(w, math.ceil(edge_x - .5)) - 1
            if xa > xb:
                continue
            if span and (sampler or xb - xa >= 8) and span(buf, w, xa, xb + 1, y):
                continue
            for x in range(xa, xb + 1):
                c = sampler(x, y) if sampler is not None else color
                if c is not None:
                    i = (y * w + x) * 4
                    if isinstance(c, int):
                        a = (c >> 24) & 0xFF
                        if a == 255 or buf[i + 3] == 0:
                            buf[i] = (c >> 16) & 0xFF
                            buf[i + 1] = (c >> 8) & 0xFF
                            buf[i + 2] = c & 0xFF
                            buf[i + 3] = a
                        elif a:
                            sa = a / 255.0
                            da = buf[i + 3] / 255.0
                            na = sa + da * (1 - sa)
                            buf[i] = int(((c >> 16) & 0xFF) * sa / max(1e-6, na) + buf[i] * da * (1 - sa) / max(1e-6, na))
                            buf[i + 1] = int(((c >> 8) & 0xFF) * sa / max(1e-6, na) + buf[i + 1] * da * (1 - sa) / max(1e-6, na))
                            buf[i + 2] = int((c & 0xFF) * sa / max(1e-6, na) + buf[i + 2] * da * (1 - sa) / max(1e-6, na))
                            buf[i + 3] = int(na * 255)


def _texture_size(bw: float, bh: float) -> tuple[int, int]:
    """Preserve wide map strips while bounding both dimensions and GPU storage."""
    # Match the atlas page budget, including its one-pixel border on each side.
    # SWF bounds come from integer twips. Remove roundoff from subtracting
    # fractional minima and maxima before deciding to add a complete texel.
    w, h = max(1, math.ceil(bw - 1e-8)), max(1, math.ceil(bh - 1e-8))
    scale = min(1.0, 4094 / max(w, h), 1534 / math.sqrt(w * h))
    return max(1, int(w * scale)), max(1, int(h * scale))


def rasterize_shape(sd: ShapeDef, bitmaps: dict, tex_base: str, out_dir: str,
                    cached_tex_name: Optional[str] = None) -> tuple[str, int, int]:
    """把 ShapeDef 光栅化为 RGBA PNG。返回 (相对 tex 名, w, h)。"""
    bx, by, bw, bh = sd.bounds
    if bw <= 0 or bh <= 0:
        return "", 0, 0
    w, h = _texture_size(bw, bh)
    # The host maps the full [0,1] texture to the exact SWF bounds. Invert
    # that mapping on both axes, including when rounding fractional bounds.
    scale = w / bw, h / bh
    buf = bytearray(w * h * 4)

    def to_px(x: float, y: float) -> tuple[float, float]:
        return ((x - bx) * scale[0], (y - by) * scale[1])

    def brush(fs):
        if fs.kind in (0x10, 0x12, 0x13) and fs.gradient:
            return _grad_sampler(fs, sd, scale, to_px, pixel_offset=0.)
        if 0x40 <= fs.kind <= 0x43 and fs.bitmap_id in bitmaps:
            return _btm_sampler(fs, bitmaps[fs.bitmap_id], sd, scale, to_px)
        return None

    fill_edges = {}
    strokes = []
    for pts, fills, line in _flatten_edges(sd.paths):
        pp = [to_px(x, y) for x, y in pts]
        if line and line <= len(sd.lines):
            if strokes and strokes[-1][0] == line and strokes[-1][1][-1] == pp[0]:
                strokes[-1][1].extend(pp[1:])
            else:
                strokes.append((line, pp))
        # A style change can split one contour into several records. Closing
        # each one separately drops entire strips of tiled fighter effects.
        # The two fill indices describe opposite sides of the same edge.
        left, right = fills
        if left != right:
            if 0 < left <= len(sd.fills):
                fill_edges.setdefault(left, []).extend(zip(pp[1:], pp))
            if 0 < right <= len(sd.fills):
                fill_edges.setdefault(right, []).extend(zip(pp, pp[1:]))
    for fi in sorted(fill_edges):
        fs = sd.fills[fi - 1]
        sampler = brush(fs)
        if not fs.kind or sampler:
            _fill_edges(buf, w, h, fill_edges[fi], fs.color, sampler, sd.non_zero_winding)
    for line, pp in strokes:
        ls = sd.lines[line - 1]
        col = ls.fill.color if ls.fill is not None else ls.color
        lw = max(1.0, ls.width * min(scale))
        paint_stroke(buf, w, h, pp, lw, ls, col, brush(ls.fill) if ls.fill else None)
    # 写 PNG（8-bit RGBA）
    name = f"tex_s{sd.shape_id}.png"
    path = os.path.join(out_dir, name)
    _write_png(path, w, h, bytes(buf))
    return name, w, h


def _grad_sampler(fs: FillStyle, sd: ShapeDef, scale, to_px, *, pixel_offset=.5):
    """Sample texel centres by default. SWF shape fills request integer coordinates."""
    grads = fs.gradient
    m = fs.matrix
    focal = max(-.999, min(.999, fs.focal)) if fs.kind == 0x13 else 0.
    disk = 1. - focal * focal
    spread = fs.spread
    linear_rgb = fs.interpolation == 1
    scale_x, scale_y = scale if isinstance(scale, tuple) else (scale, scale)
    det = m[0] * m[3] - m[1] * m[2]
    # 渐变空间：linear 沿 x 轴；radial 距原点半径

    def sample(x: int, y: int):
        # Flash evaluates the gradient at integer device coordinates.
        # Bitmap textures retain their separate half-texel convention.
        sx = (x + pixel_offset) / scale_x + sd.bounds[0]
        sy = (y + pixel_offset) / scale_y + sd.bounds[1]
        if abs(det) < 1e-9:
            t = 0.0
        else:
            dx, dy = sx - m[4], sy - m[5]
            gx = (m[3] * dx - m[2] * dy) / det
            gy = (-m[1] * dx + m[0] * dy) / det
            gx *= 20.0
            gy *= 20.0
            if fs.kind == 0x10:
                t = (gx + 16384.0) / 32768.0
            elif focal:
                # Solve the ray from the focal point to the unit circle.
                x0, y0 = gx / 16384. - focal, gy / 16384.
                t = (math.sqrt(x0*x0 + disk*y0*y0) + focal*x0) / disk
            else:
                t = (gx * gx + gy * gy) ** 0.5 / 16384.0
        if spread == 1:
            t = 1. - abs(t % 2. - 1.)
        elif spread == 2:
            t %= 1.
        # A nonzero first ratio gives a solid core, e.g. a radial effect
        # with stops at 154 and 255 only starts fading at radius 154/255.
        ratio = t * 255
        prev_r, prev_c = grads[0]
        if ratio <= prev_r:
            return prev_c
        for r, c in grads[1:]:
            if ratio <= r:
                return _lerp_color(prev_c, c, (ratio - prev_r) / (r - prev_r), linear_rgb)
            prev_r, prev_c = r, c
        return grads[-1][1]
    # The native sampler starts at the texel centre. Compensate in
    # shape space to keep both backends on the same gradient lattice.
    shift = pixel_offset - .5
    origin = (sd.bounds[0] + shift / scale_x, sd.bounds[1] + shift / scale_y)
    sample.span = gradient_span(m, (scale_x, scale_y), origin, grads, fs.kind != 0x10,
                                spread, linear_rgb, focal)
    return sample


_TO_LINEAR = tuple((v / 255.) ** 2.2 for v in range(256))


def _lerp_color(a: int, b: int, t: float, linear_rgb=False) -> int:
    def ch(c, sh):
        return (c >> sh) & 0xFF
    if linear_rgb:
        # Flash interpolates alpha separately, even for linear-light RGB.
        result = int(ch(a,24) + (ch(b,24) - ch(a,24)) * t) << 24
        for shift in (16, 8, 0):
            v = _TO_LINEAR[ch(a,shift)]
            w = _TO_LINEAR[ch(b,shift)]
            result |= int((v + (w - v) * t) ** (1 / 2.2) * 255. + .5) << shift
        return result
    return ((int(ch(a, 24) + (ch(b, 24) - ch(a, 24)) * t) << 24) |
            (int(ch(a, 16) + (ch(b, 16) - ch(a, 16)) * t) << 16) |
            (int(ch(a, 8) + (ch(b, 8) - ch(a, 8)) * t) << 8) |
            int(ch(a, 0) + (ch(b, 0) - ch(a, 0)) * t))


def _filter_channel(tl: int, tr: int, bl: int, br: int, fx: int, fy: int) -> int:
    # AIR's software renderer truncates after each pass, vertical first.
    left = tl + (((bl - tl) * fy) >> 8)
    right = tr + (((br - tr) * fy) >> 8)
    return left + (((right - left) * fx) >> 8)


def _bilinear(rgba: bytes, w: int, h: int, u: int, v: int, clipped: bool) -> int:
    """Filter premultiplied channels at 16.16 bitmap coordinates."""
    # Texel centers lie at n + .5. Keep the upper eight fractional bits.
    # For a clipped fill the center is in bounds, so clamp just the footprint.
    x, fx = divmod((u >> 8) - 128, 256)
    y, fy = divmod((v >> 8) - 128, 256)
    if clipped:
        x1, y1 = min(w - 1, x + 1), min(h - 1, y + 1)
        x, y = max(x, 0), max(y, 0)
    else:
        x, y = x % w, y % h
        x1, y1 = (x + 1) % w, (y + 1) % h
    i, j = (y*w + x)*4, (y*w + x1)*4
    k, l = (y1*w + x)*4, (y1*w + x1)*4
    a, b, c, d = rgba[i+3], rgba[j+3], rgba[k+3], rgba[l+3]
    if a == b == c == d == 255:
        r = _filter_channel(rgba[i], rgba[j], rgba[k], rgba[l], fx, fy)
        g = _filter_channel(rgba[i+1], rgba[j+1], rgba[k+1], rgba[l+1], fx, fy)
        blue = _filter_channel(rgba[i+2], rgba[j+2], rgba[k+2], rgba[l+2], fx, fy)
        return 0xff000000 | (r << 16) | (g << 8) | blue
    alpha = _filter_channel(a, b, c, d, fx, fy)
    if not alpha:
        return 0
    # The PNG and the CPU compositor use straight RGBA. Only unpremultiply
    # after filtering so hidden colors in transparent texels cannot bleed.
    pixel = alpha
    for channel in range(3):
        value = _filter_channel((rgba[i+channel] * a + 127) // 255,
                                (rgba[j+channel] * b + 127) // 255,
                                (rgba[k+channel] * c + 127) // 255,
                                (rgba[l+channel] * d + 127) // 255, fx, fy)
        pixel = (pixel << 8) | ((value * 255 + alpha // 2) // alpha)
    return pixel


def _bitmap_grid(fs: FillStyle, sd: ShapeDef, scale):
    """16.16 texel positions shared by RGBA and indexed rasterization."""
    m = fs.matrix
    scale_x, scale_y = scale if isinstance(scale, tuple) else (scale, scale)

    det = m[0] * m[3] - m[1] * m[2]
    if abs(det) < 1e-9:
        return None
    # Invert the full SWF matrix (twips per bitmap pixel). Both the shape
    # origin and the translation have already been converted to pixels.
    du, dv = sd.bounds[0] - m[4], sd.bounds[1] - m[5]
    a, b, c, d = (m[3] * 20 / det, -m[1] * 20 / det,
                  -m[2] * 20 / det, m[0] * 20 / det)
    u0, v0 = round((a * du + c * dv) * 65536), round((b * du + d * dv) * 65536)
    # AIR steps by the rounded 16.16 inverse matrix, which matters on wide
    # backgrounds. Fold the destination pixel center into the translation.
    a, b = round(a * 65536 / scale_x), round(b * 65536 / scale_x)
    c, d = round(c * 65536 / scale_y), round(d * 65536 / scale_y)
    return a, b, c, d, u0 + (a+c)//2, v0 + (b+d)//2


def _btm_sampler(fs: FillStyle, bmp, sd: ShapeDef, scale, to_px):
    w, h = bmp.width, bmp.height
    rgba = bmp.rgba
    if not rgba or w <= 0 or h <= 0:
        return None
    grid = _bitmap_grid(fs, sd, scale)
    if grid is None:
        return lambda x, y: 0
    a, b, c, d, u0, v0 = grid
    clipped = fs.kind in (0x41, 0x43)
    smooth = fs.kind in (0x40, 0x41)
    aligned = (a, b, c, d) == (65536, 0, 0, 65536)
    if aligned and (u0 & 65535) == (v0 & 65535) == 32768:
        smooth = False

    def sample(x: int, y: int):
        gx = a * x + c * y + u0
        gy = b * x + d * y + v0
        px, py = gx >> 16, gy >> 16
        if clipped and not (0 <= px < w and 0 <= py < h):
            return 0
        if smooth:
            return _bilinear(rgba, w, h, gx, gy, clipped)
        if not clipped:
            px %= w
            py %= h
        i = (py * w + px) * 4
        r_, g_, b_, a_ = rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]
        return (a_ << 24) | (r_ << 16) | (g_ << 8) | b_
    # Most fighter cels are unscaled rectangular bitmap fills. Copy each
    # clipped span into transparent pixels without a Python call per texel.
    fast = span_sampler(rgba,w,h,grid,clipped,smooth)
    if aligned and not smooth:
        dx, dy = u0 >> 16, v0 >> 16

        def span(buf, stride, left, right, y):
            sy = y + dy
            if clipped and (sy < 0 or sy >= h or left + dx < 0 or right + dx > w):
                # The reference writes transparent black outside a clipped
                # source when the destination has zero alpha. A byte copy
                # of only the intersection would retain stale hidden RGB.
                return bool(fast and fast(buf, stride, left, right, y))
            dest = (y * stride + left) * 4
            count = right - left
            if buf[dest+3:dest+4*count:4].count(0) != count:
                return bool(fast and fast(buf,stride,left,right,y))
            x = (left + dx) % w
            while count:
                src = ((sy % h) * w + x) * 4
                run = min(count, w-x)
                buf[dest:dest+4*run] = rgba[src:src+4*run]
                count -= run
                dest += 4*run
                x = 0
            return True

        sample.span = span
    elif fast:
        sample.span = fast
    return sample


_png_sink = ContextVar("png_sink", default=None)


@contextmanager
def compact_images(enabled: bool):
    """Keep small PNGs for the ZIP writer, spilling large packs to disk."""
    images = {}
    remaining = 12 * 1024**2

    def capture(path, data):
        nonlocal remaining
        name = os.path.basename(path)
        remaining += len(images.pop(name, b""))
        if len(data) > remaining:
            return False
        remaining -= len(data)
        images[name] = data
        return True

    token = _png_sink.set(capture if enabled else None)
    try:
        yield images
    finally:
        _png_sink.reset(token)


def _write_png(path: str, w: int, h: int, rgba: bytes, *, palette: Optional[bytes] = None) -> None:
    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    raw = bytearray()
    stride = w if palette else w * 4
    for y in range(h):
        raw.append(0)
        raw += rgba[y * stride:(y + 1) * stride]
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 3 if palette else 6, 0, 0, 0))
    if palette:
        png += chunk(b"PLTE", b"".join(palette[i:i+3] for i in range(0, len(palette), 4)))
        png += chunk(b"tRNS", palette[3::4])
    png += chunk(b"IDAT", zlib.compress(raw, 6))
    png += chunk(b"IEND", b"")
    sink = _png_sink.get()
    if sink and sink(path, png):
        return
    with open(path, "wb") as f:
        f.write(png)


def export_lossless(bitmaps, symbols, pack_dir):
    """Standalone BitmapData symbols also need an image outside their shape fills."""
    entries = {}
    for cid in symbols:
        bm = bitmaps.get(cid)
        if bm is None or bm.kind not in ("lossless", "lossless2"):
            continue
        pixels = bm.rgba
        if pixels is None:
            continue
        name = f"tex_b{cid}.png"
        _write_png(os.path.join(pack_dir, name), bm.width, bm.height, pixels)
        entries[str(cid)] = {"tex": name, "w": bm.width, "h": bm.height, "kind": bm.kind}
    return entries


def export_timelines(doc):
    """Build indexed snapshots independently of the texture generation step."""
    # 3) Sprite 显示列表
    from compiler.assets.swf_model import sprite_bounds
    sprites: dict[str, dict] = {}
    for sid, sp in doc.sprites.items():
        frames = []
        for fr in sp.frames:
            d = {}
            for depth in sorted(fr.display):
                pl = fr.display[depth]
                m = pl.matrix
                ct_alpha = round(pl.ct[3], 4) if pl.has_ct else 1.0
                d[str(depth)] = [pl.character_id, pl.name, round(m.a, 6), round(m.b, 6),
                                 round(m.c, 6), round(m.d, 6), round(m.tx, 3), round(m.ty, 3),
                                 ct_alpha, 0 if (pl.has_visible and not pl.visible) else 1,
                                 pl.blend_mode, pl.clip_depth]
            frames.append(d)
        cls_name = doc.class_of(sid)
        sb = sprite_bounds(doc, sid, 1)
        bounds = [round(sb.x, 3), round(sb.y, 3), round(sb.w, 3), round(sb.h, 3)] if sb else [0, 0, 0, 0]
        sprites[str(sid)] = {"symbol": sid, "cls": cls_name, "frames": frames,
                             "frame_count": len(frames), "bounds": bounds,
                             "labels": {k: v for k, v in sp.labels.items()}}

    # 4) 顶层帧（面板/地图/角色站台）
    top_frames = []
    for fr in doc.top_frames:
        d = {}
        for depth in sorted(fr.display):
            pl = fr.display[depth]
            m = pl.matrix
            ct_alpha = round(pl.ct[3], 4) if pl.has_ct else 1.0
            d[str(depth)] = [pl.character_id, pl.name, round(m.a, 6), round(m.b, 6),
                             round(m.c, 6), round(m.d, 6), round(m.tx, 3), round(m.ty, 3),
                             ct_alpha, 0 if (pl.has_visible and not pl.visible) else 1,
                             pl.blend_mode, pl.clip_depth]
        top_frames.append(d)

    # 5) 角色变体表：每个顶层帧上 name=="mc" 的放置 → sprite id
    variants = []
    for fi, fr in enumerate(doc.top_frames):
        for depth in sorted(fr.display):
            pl = fr.display[depth]
            if pl.name == "mc" and pl.character_id in doc.sprites:
                m = pl.matrix
                variants.append({
                    "topFrame": fi + 1,
                    "sprite": pl.character_id,
                    "cls": doc.class_of(pl.character_id),
                    "m": [m.a, m.b, m.c, m.d, m.tx, m.ty],
                })

    return {"sprites": sprites, "topFrames": top_frames, "variants": variants,
            "topLabels": doc.top_labels}


def _source_path(path: str) -> str:
    """Prefer project-relative SWF paths. Mods can live on a different Windows volume."""
    try:
        return os.path.relpath(path, ROOT).replace("\\", "/")
    except ValueError:
        return os.path.abspath(path).replace("\\", "/")


def _graphics_swf(raw: bytes) -> bytes:
    """Normalize CWS once for the timeline, bitmap and ABC readers."""
    if raw[:3] != b"CWS":
        return raw
    declared = struct.unpack_from("<I", raw, 4)[0]
    stream = zlib.decompressobj()
    body = stream.decompress(raw[8:]) + stream.flush()
    # Some exporters omit the zlib end marker. Accept that only when the
    # SWF's complete declared body is present. Corrupt checksums still raise.
    if not stream.eof and len(body) != declared - 8:
        raise GfxError("incomplete CWS body")
    return b"FWS" + raw[3:8] + body


class _CompressedBitmap:
    """Defer lossless cels to their referencing shape, keeping peak memory bounded."""
    def __init__(self, code, payload):
        self.code, self.payload = code, payload
        self.kind = "lossless2" if code == 36 else "lossless"
        self.width, self.height = struct.unpack_from("<HH", payload, 3)

    @property
    def rgba(self):
        return parse_bitmap_tag_lenient(self.code, bytes(self.payload)).rgba


def _rectangle_fill(sd: ShapeDef, *, quarter_grid: bool = False) -> Optional[FillStyle]:
    """Recognize a single axis-aligned bitmap rectangle without a stroke."""
    if len(sd.paths) != 1:
        return None
    p = sd.paths[0]
    if p.line or len(p.edges) != 5 or bool(p.fill0) == bool(p.fill1):
        return None
    fi = p.fill0 or p.fill1
    if not 0 < fi <= len(sd.fills):
        return None
    fill = sd.fills[fi-1]
    if not 0x40 <= fill.kind <= 0x43:
        return None
    x, y, w, h = sd.bounds
    if w <= 0 or h <= 0 or [edge[0] for edge in p.edges] != ["M","L","L","L","L"]:
        return None
    # Checking both corners and edges excludes bow ties and open contours.
    pts = [(round(a-x,6),round(b-y,6)) for _,a,b in p.edges]
    w, h = round(w,6), round(h,6)
    if quarter_grid and pts[0] == pts[-1]:
        # Exporters sometimes close a bitmap contour one twip off the
        # declared edge. Accept that edge only on the same quarter pixel.
        def edge(value, lo, length):
            target = 0 if value < length / 2 else length
            delta = abs(value - target)
            same = round((lo + value) * 4) == round((lo + target) * 4)
            return target if delta <= .05 + 1e-7 and same else value
        pts = [(edge(u, x, w), edge(v, y, h)) for u, v in pts]
    if (pts[0] != pts[-1] or set(pts) != {(0,0), (w,0), (0,h), (w,h)} or
            any(a != c and b != d for (a,b),(c,d) in zip(pts,pts[1:]))):
        return None
    return fill


def _single_bitmap(sd: ShapeDef, bitmaps: dict) -> Optional[int]:
    """A full 1:1 rectangle produces exactly the original bitmap's PNG."""
    fill = _rectangle_fill(sd)
    if not fill:
        return None
    image = bitmaps.get(fill.bitmap_id)
    x, y, w, h = sd.bounds
    if (image and (w,h) == (image.width,image.height) == _texture_size(w,h) and
            fill.matrix == (20,0,0,20,x,y)):
        return fill.bitmap_id
    return None


def _complete_fill(sd: ShapeDef, fill: FillStyle, width: int, height: int) -> bool:
    if any(f is not fill and not (0x40 <= f.kind <= 0x43 and f.bitmap_id == 0xffff)
           for f in sd.fills):
        return False
    x, y, w, h = sd.bounds
    a, b, c, d, tx, ty = fill.matrix
    # A clipped rectangular image must map its entire source, including
    # the far edge within half a twip. Cropped sheets keep their baked UVs.
    return (not b and not c and a > 0 and d > 0 and (tx, ty) == (x, y)
            and abs(a*width - 20*w) <= .5 + 1e-7 and abs(d*height - 20*h) <= .5 + 1e-7)


def _has_source_bounds(shape: dict, stage: tuple) -> bool:
    if "tiles" in shape:
        return False
    x, y, width, height = shape["bounds"]
    w, h = shape["w"], shape["h"]
    # A baked shape can be larger on one axis yet lose source rows on
    # the other. The old index did not retain the bitmap's fill matrix.
    baked = shape.get("tex", "").startswith("tex_s")
    if not baked and (x, y, width, height) != stage and width <= w + 1e-7 and height <= h + 1e-7:
        return False
    return min(width, height) > 0 and (w, h) == _texture_size(width, height)


def has_source_surfaces(index: dict) -> bool:
    """Check v1/v2 indexes without reading, inflating or parsing each SWF."""
    stage = tuple(index.get("stage", ()))
    return bool(index.get("textures_only") and index.get("bitmap_lossless_count")
                and any(_has_source_bounds(s, stage) for s in index["shapes"].values()))


def _lossless_surface(sd: ShapeDef, bitmaps: dict, stage: tuple, exported: dict,
                      directory: str) -> Optional[dict]:
    """Keep a smooth full-stage backdrop at source resolution for camera zooms."""
    # Actor movies can declare a tiny stage. A sprite merely larger than
    # that stage is not evidence of a full-screen image.
    if sd.bounds != stage or min(stage[2:]) <= 0:
        return None
    w, h = stage[2:]
    fill = _rectangle_fill(sd)
    if not fill or fill.kind != 0x41:
        return None
    bm = bitmaps.get(fill.bitmap_id)
    if not bm or bm.kind not in ("lossless", "lossless2"):
        return None
    width, height = bm.width, bm.height
    if width <= w or height <= h or max(width, height) > 4094:
        return None
    if not _complete_fill(sd, fill, width, height):
        return None
    key = str(fill.bitmap_id)
    if key not in exported:
        # Allocate at most 24 MiB of uncompressed source pixels per pack.
        # Shared fills reuse the same texture and are counted only once.
        pixels = sum(entry["w"]*entry["h"] for entry in exported.values())
        if pixels + width*height > 6*1024*1024:
            return None
        exported.update(export_lossless(bitmaps, [fill.bitmap_id], directory))
    return exported.get(key)


def _bitmap_tiles(shape: ShapeDef, bitmaps: dict) -> list:
    """Keep the source grid for complete point fills and oversized mosaics."""
    if len(shape.paths) < 2:
        # Resampling a nonuniform point fill to its local bounds loses detail
        # before the camera transform. Keep the original bitmap as a single
        # tile. Group filters and masks can still use the existing baked shape.
        fill = _rectangle_fill(shape)
        if not fill or fill.kind != 0x43 or not fill.matrix:
            return []
        image = bitmaps.get(fill.bitmap_id)
        if not image or image.kind not in ("lossless", "lossless2"):
            return []
        width, height = image.width, image.height
        x, y, w, h = shape.bounds
        bw, bh = _texture_size(w, h)
        if (min(width, height) < 1 or max(width, height) > 4094
                or (width <= bw and height <= bh)
                or not _complete_fill(shape, fill, width, height)):
            return []
        return [[fill.bitmap_id, x, y, x + w, y + h, 0, 0, 1, 1, 0]]
    bx, by, w, h = shape.bounds
    bw, bh = _texture_size(w, h)
    if bw + 1e-7 >= w and bh + 1e-7 >= h:
        return []
    result = []
    loses_detail = False
    last_fill = 0
    # Only independent rectangles, in SWF fill order. Reusing one fill
    # across contours can describe holes rather than painted rectangles.
    for path in shape.paths:
        if not path.line and not path.fill0 and not path.fill1:
            continue
        fill_id = path.fill0 or path.fill1
        if (path.line or (path.fill0 and path.fill1) or not last_fill < fill_id <= len(shape.fills)
                or len(result) == 128):
            return []
        last_fill = fill_id
        fill = shape.fills[fill_id - 1]
        image = bitmaps.get(fill.bitmap_id)
        if (fill.kind not in (0x40, 0x41, 0x42, 0x43) or not image
                or image.kind not in ("lossless2", "lossless") or not fill.matrix):
            return []
        a, b, c, d, tx, ty = fill.matrix
        width, height = image.width, image.height
        if b or c or not a or not d or min(width, height) < 1 or max(width, height) > 4094:
            return []
        if [e[0] for e in path.edges] != ["M", "L", "L", "L", "L"]:
            return []
        points = [(round(x * 20), round(y * 20)) for _, x, y in path.edges]
        xs, ys = zip(*points)
        if (points[-1] != points[0] or len(set(points)) != 4 or
                len(set(xs)) != 2 or len(set(ys)) != 2 or any(
                x0 != x1 and y0 != y1 for (x0, y0), (x1, y1) in zip(points, points[1:]))):
            return []
        x0, y0, x1, y1 = min(xs) / 20, min(ys) / 20, max(xs) / 20, max(ys) / 20
        if (x0 < bx or y0 < by or x1 > bx + w + 1e-7 or y1 > by + h + 1e-7):
            return []
        sx, sy = a * width / 20, d * height / 20
        # A repeated fill is safe only inside the first copy. Keep both UVs
        # for cropped and reflected regions. Tolerate half a twip at edges.
        if (x0 < min(tx, tx + sx) - 0.025 or x1 > max(tx, tx + sx) + 0.025 or
                y0 < min(ty, ty + sy) - 0.025 or y1 > max(ty, ty + sy) + 0.025):
            return []
        uv = [max(0, min(1, val)) for val in (
            (x0 - tx) / sx, (y0 - ty) / sy, (x1 - tx) / sx, (y1 - ty) / sy)]
        # A large effect can already be enlarged in the baked texture.
        # Keep it unless a visible source region was actually downsampled.
        source_w = abs(uv[2] - uv[0]) * width
        source_h = abs(uv[3] - uv[1]) * height
        if source_w > (x1 - x0) * bw / w + .5 or source_h > (y1 - y0) * bh / h + .5:
            loses_detail = True
        result.append([fill.bitmap_id, x0, y0, x1, y1, *uv, int(fill.kind < 0x42)])
    return result if loses_detail and len(result) > 1 else []


def _lossless_tiles(shape: ShapeDef, bitmaps: dict, exported: dict, directory) -> list:
    """Limit extra source tiles to 40 MiB of RGBA data per pack."""
    tiles = _bitmap_tiles(shape, bitmaps)
    if not tiles:
        return []
    new_ids = sorted({t[0] for t in tiles if str(t[0]) not in exported})
    pixels = sum(b["w"]*b["h"] for b in exported.values())
    if pixels + sum(bitmaps[k].width*bitmaps[k].height for k in new_ids) > 10*1024*1024:
        return []
    if not new_ids:
        return tiles
    entries = export_lossless(bitmaps, new_ids, directory)
    if len(entries) != len(new_ids):
        return []
    exported.update(entries)
    return tiles


def _scaled_jpeg(sd: ShapeDef, images: dict) -> Optional[dict]:
    """Use the original texture for an entire, scaled, clipped bitmap fill."""
    fill = _rectangle_fill(sd)
    if not fill or fill.kind not in (0x41, 0x43):
        return None
    source = images.get(str(fill.bitmap_id))
    if not source or source.get("kind") not in ("jpeg2", "jpeg3"):
        return None
    width, height = source["w"], source["h"]
    w, h = sd.bounds[2:]
    # Recover detail lost by shrinking bitmaps to their local SWF bounds.
    # Keep existing enlarged surfaces, where AIR can already have applied
    # the authored interpolation before the final camera transform.
    baked_w, baked_h = _texture_size(w, h)
    if (width < baked_w or height < baked_h or (width, height) == (baked_w, baked_h) or
            (width, height) != _texture_size(width, height)):
        return None
    return source if _complete_fill(sd, fill, width, height) else None


def _point_jpeg_tile(sd: ShapeDef, images: dict) -> list:
    """Keep one downsampled bitmap crop in its original nearest-neighbor grid."""
    if not images:
        return []
    fill = _rectangle_fill(sd, quarter_grid=True)
    if not fill or fill.kind not in (0x42, 0x43) or not fill.matrix:
        return []
    image = images.get(str(fill.bitmap_id))
    if not image or image.get("kind") not in ("jpeg2", "jpeg3"):
        return []
    width, height = image["w"], image["h"]
    a, b, c, d, tx, ty = fill.matrix
    if b or c or not a or not d or min(width, height) < 1 or max(width, height) > 4094:
        return []
    x, y, w, h = sd.bounds
    x1, y1 = x + w, y + h
    sx, sy = a * width / 20, d * height / 20
    # A repeated fill must stay in one copy. Crossed seams, margins and
    # compound paths retain the original bake, as do all group effects.
    if (x < min(tx, tx + sx) - .025 or x1 > max(tx, tx + sx) + .025 or
            y < min(ty, ty + sy) - .025 or y1 > max(ty, ty + sy) + .025):
        return []
    uv = [max(0, min(1, value)) for value in (
        (x - tx) / sx, (y - ty) / sy, (x1 - tx) / sx, (y1 - ty) / sy)]
    bw, bh = _texture_size(w, h)
    # Complete clipped rectangles can lose rows or columns independently.
    # For a crop, keep the existing two-axis test so its sampling phase
    # cannot move at a repeated seam or a partially covered edge.
    if (fill.kind == 0x43 and (width > bw or height > bh)
            and _complete_fill(sd, fill, width, height)):
        return [[fill.bitmap_id, x, y, x1, y1, 0, 0, 1, 1, 0]]
    if width * abs(uv[2] - uv[0]) <= bw + .5 or height * abs(uv[3] - uv[1]) <= bh + .5:
        return []
    return [[fill.bitmap_id, x, y, x1, y1, *uv, 0]]


def has_point_jpegs(index: dict) -> bool:
    """Skip old packs without a baked shape smaller than a source JPEG."""
    if not index.get("textures_only"):
        return False
    w = h = 0
    for item in index.get("bitmaps", {}).values():
        if item.get("kind") in ("jpeg2", "jpeg3") and max(item["w"], item["h"]) <= 4094:
            w, h = max(w, item["w"]), max(h, item["h"])
    return any("tiles" not in s and (s["w"] < w or s["h"] < h) and s["tex"].startswith("tex_s")
               for s in index["shapes"].values())


def upgrade_bitmap_refs(raw: bytes, index: dict, *, staging: str = "",
                        include_jpeg: bool = True) -> list[int]:
    """Update only eligible shape references, leaving the original files intact."""
    if hashlib.sha256(raw).hexdigest() != index["swf_sha256"]:
        raise ValueError("texture index does not match the source SWF")
    if not index.get("textures_only"):
        return []  # Legacy full packs can include baked timeline data.
    images = index["bitmaps"]
    stage = tuple(index.get("stage", ()))
    large = bool(staging) and has_source_surfaces(index)
    jpeg = include_jpeg and any(entry.get("kind") in ("jpeg2", "jpeg3") for entry in images.values())
    if not large and not jpeg:
        return []
    _, body = decompress_swf(_graphics_swf(raw))
    changed = []
    sources, surfaces, tile_images = {}, {}, {}
    # Keep tagged image data as slices of the decompressed movie. Decode
    # only bitmaps actually used by an eligible rectangle or mosaic.
    for code, pay in _graphics_tags(memoryview(body)):
        if large and code in (20, 36):
            sources[struct.unpack_from("<H", pay)[0]] = _CompressedBitmap(code, pay)
        if code not in (2, 22, 32, 83):
            continue
        dst = index["shapes"].get(str(struct.unpack_from("<H", pay)[0]))
        if not dst or (not jpeg and not _has_source_bounds(dst, stage)):
            continue
        sd = parse_shape(bytes(pay), code)
        if tuple(dst["bounds"]) != sd.bounds:
            continue
        if (dst["w"], dst["h"]) != _texture_size(*sd.bounds[2:]):
            continue
        image = _scaled_jpeg(sd, images) if jpeg else None
        if not image and large:
            image = _lossless_surface(sd, sources, stage, surfaces, staging)
        if not image and "tiles" not in dst:
            tiles = _point_jpeg_tile(sd, images) if jpeg else []
            if not tiles and large:
                tiles = _lossless_tiles(sd, sources, tile_images, staging)
            if tiles:
                dst["tiles"] = tiles
                changed.append(sd.shape_id)
        if not image or dst["tex"] == image["tex"]:
            continue
        dst.update(tex=image["tex"], w=image["w"], h=image["h"])
        changed.append(sd.shape_id)
    images.update(tile_images)
    return changed


def _nearest_indices(indices, sw, sh, w, h, grid, clipped):
    """Gather a scanline in C, reusing repeated rows when a cel is enlarged."""
    if not grid or grid[1] or grid[2] or not sw or not sh:
        return None
    a, _, _, d, u0, v0 = grid
    cols = [(a*x+u0) >> 16 for x in range(w)]
    rows = [(d*y+v0) >> 16 for y in range(h)]
    if clipped:
        if min(cols) < 0 or max(cols) >= sw or min(rows) < 0 or max(rows) >= sh:
            return None  # A transparent margin might require another palette entry.
    else:
        cols = [x % sw for x in cols]
        rows = [y % sh for y in rows]
    gather = operator.itemgetter(*cols)
    out = bytearray()
    last = -1
    for y in rows:
        if y != last:
            row = indices[y*sw:(y+1)*sw]
            sampled = bytes(gather(row)) if w > 1 else row[cols[0]:cols[0]+1]
            last = y
        out.extend(sampled)
    return bytes(out)


def _export_indexed_cel(sd: ShapeDef, bitmaps: dict, out_dir: str) -> Optional[tuple[str, int, int]]:
    """Preserve palette indices where the SWF does not interpolate colors."""
    fill = _rectangle_fill(sd)
    if not fill:
        return None
    image = bitmaps.get(fill.bitmap_id)
    if not isinstance(image, _CompressedBitmap):
        return None
    x, y, bw, bh = sd.bounds
    w, h = _texture_size(bw,bh)
    direct = ((bw,bh) == (image.width,image.height) == (w,h) and
              fill.matrix == (20,0,0,20,x,y))
    if not direct and fill.kind in (0x40,0x41):
        return None
    pixels = indexed_bitmap(image.code, image.payload)
    if pixels is None:
        return None
    palette, indices = pixels
    if not direct:
        grid = _bitmap_grid(fill,sd,(w/bw,h/bh))
        indices = _nearest_indices(indices,image.width,image.height,w,h,grid,fill.kind == 0x43)
        if indices is None:
            return None
    name = f"tex_s{sd.shape_id}.png"
    _write_png(os.path.join(out_dir, name), w, h, indices, palette=palette)
    return name, w, h


def _graphics_tags(body: bytes | memoryview):
    # 从头遍历标签（跳过 header）
    nb = body[0] >> 3
    pos = (5 + nb * 4 + 7) // 8 + 4
    while pos + 2 <= len(body):
        th = struct.unpack_from("<H", body, pos)[0]
        pos += 2
        code = th >> 6
        ln = th & 63
        if ln == 63:
            ln = struct.unpack_from("<I", body, pos)[0]
            pos += 4
        pay = body[pos:pos + ln]
        pos += ln
        yield code, pay
        if code == 0:
            return


def build_gfx_pack(swf_path: str, out_dir: str, id_hint: Optional[str] = None,
                   verbose: bool = True, *, textures_only: bool = False,
                   source_name: Optional[str] = None, raw: Optional[bytes] = None) -> dict:
    t0 = time.time()
    if raw is None:
        with open(swf_path, "rb") as stream:
            raw = stream.read()
    sha = hashlib.sha256(raw).hexdigest()
    raw = _graphics_swf(raw)
    ver, body = decompress_swf(raw)
    if textures_only:
        # The native SWF player reads sprite timelines itself. Some mod files
        # contain legacy placement records that the offline model rejects.
        reader = Reader(body)
        stage = reader.skip_rect()
        doc = SwfDoc(version=ver, frame_rate=reader.u16()/256, frame_count=reader.u16(), stage=stage)
        del raw
    else:
        doc = parse_swf(raw)
    name = id_hint or os.path.splitext(os.path.basename(swf_path))[0]
    pack_dir = os.path.join(out_dir, f"gfxpack_{name}")
    os.makedirs(pack_dir, exist_ok=True)

    # 1) 位图 tags（按 id）
    bitmaps: dict[int, object] = {}
    jpeg_defs: dict[int, dict] = {}
    raw_shapes: dict[int, tuple[int, bytes]] = {}
    bitmap_errors = []
    from collections import Counter
    tag_stats = Counter()
    for code, pay in _graphics_tags(body):
        tag_stats[code] += 1
        if code == 0:
            break
        if code in (2, 22, 32, 83):
            cid = struct.unpack_from("<H", pay, 0)[0]
            raw_shapes[cid] = (code, pay)
        if textures_only and code in (56, 76):  # ExportAssets / SymbolClass
            reader = Reader(pay)
            for _ in range(reader.u16()):
                cid, cls = reader.u16(), reader.cstr()
                if cls and (code == 76 or cid not in doc.symbol_classes):
                    doc.symbol_classes[cid] = cls
        if code in (20, 21, 35, 36, 90, 6):
            cid = struct.unpack_from("<H", pay, 0)[0]
            try:
                bm = (_CompressedBitmap(code, pay) if textures_only and code in (20, 36)
                      else parse_bitmap_tag_lenient(code, pay))
                bitmaps[cid] = bm
                if bm.kind in ("jpeg2", "jpeg3"):
                    jpeg_defs[cid] = {"id": cid, "kind": bm.kind, "w": bm.width, "h": bm.height,
                                      "jpeg": bm.jpeg, "alpha": bm.alpha}
            except Exception as e:  # noqa: BLE001
                bitmap_errors.append(f"{cid}: {e}")
                if verbose and code != 6:
                    print(f"  [gfx] bitmap {cid} tag {code} skipped: {e}")

    # A complete JPEG cel already has exactly the PNG the renderer needs.
    # Only keep a decoded plane resident if another fill samples its pixels.
    sampled = set()
    aliases = {}
    if textures_only and jpeg_defs:
        for sid, (code, pay) in raw_shapes.items():
            try:
                sd = parse_shape(pay, code)
            except (GfxError, IndexError, struct.error):
                continue  # The rasterization pass reports malformed shapes.
            cid = _single_bitmap(sd, bitmaps)
            if cid in jpeg_defs:
                aliases[sid] = cid
            else:
                sampled.update(f.bitmap_id for f in sd.fills)

    # Decode JPEG and alpha planes before the only rasterization pass.
    jpeg_meta = {}
    img_tool = os.path.join(ROOT, "engine", "build", "Release", "bvn_imgtool.exe")
    import subprocess
    if not os.path.exists(img_tool):
        img_tool = os.path.join(ROOT, "engine", "build", "Debug", "bvn_imgtool.exe")
    for cid, jd in jpeg_defs.items():
        jp = os.path.join(pack_dir, f"_tmp_{cid}.jpg")
        raw_out = os.path.join(pack_dir, f"_tmp_{cid}.rgba")
        try:
            decoded = decode_image(jd["jpeg"], jd["w"], jd["h"])
            if decoded is None:
                # Standalone tool remains available on machines without the
                # optional native importer. Only ASCII basenames cross argv.
                with open(jp, "wb") as f:
                    f.write(jd["jpeg"])
                cmd = [img_tool, "decode-jpeg", os.path.basename(jp), os.path.basename(raw_out)]
                r = subprocess.run(cmd, cwd=pack_dir, capture_output=True, timeout=60,
                                   creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
                if r.returncode != 0:
                    raise RuntimeError(r.stderr.decode("utf-8", "replace")[:120])
                with open(raw_out, "rb") as f:
                    data = f.read()
                if data[:8] != b"BVNRGBA1":
                    raise RuntimeError("bad rgba file")
                w, h = struct.unpack_from("<II", data, 8)
                if len(data) != 16 + w * h * 4:
                    raise GfxError("invalid JPEG pixel count")
                pixels = data[16:]
            else:
                w, h, pixels = decoded
            rgba = jpeg_alpha_pixels(pixels, jd["alpha"])
            # 保存为 PNG 供 Host 直接加载（gfx pack 运行时只需 PNG）
            tex_name = f"tex_b{cid}.png"
            _write_png(os.path.join(pack_dir, tex_name), w, h, rgba)
            # 同时放进 bitmaps 供 Shape 光栅化取样（复用同一 RGBA）
            if not textures_only:
                wm = os.path.join(pack_dir, f"bmp_{cid}.jpg")
                with open(wm, "wb") as f:
                    f.write(jd["jpeg"])
            entry = {"tex": tex_name, "w": w, "h": h, "kind": jd["kind"]}
            jpeg_meta[str(cid)] = entry
            if not textures_only or cid in sampled or (w,h) != (jd["w"],jd["h"]):
                bitmaps[cid].rgba = rgba
            bitmaps[cid].width, bitmaps[cid].height = w, h
        except Exception as e:  # noqa: BLE001
            bitmap_errors.append(f"{cid}: {e}")
            if verbose:
                print(f"  [gfx] jpeg {cid} decode failed: {e}")
        finally:
            for x in (jp, raw_out):
                if x and os.path.exists(x):
                    try: os.remove(x)
                    except OSError: pass
    shapes_tex: dict[int, dict] = {}
    n_shape_fail = 0
    surfaces, tile_images = {}, {}
    stage_bounds = (doc.stage.x, doc.stage.y, doc.stage.w, doc.stage.h)
    for sid, (code, pay) in raw_shapes.items():
        try:
            sd = parse_shape(pay, code)
            if sd.bounds[2] <= 0 or sd.bounds[3] <= 0:
                # 空形状/仅描边：仍尝试以 edge_bounds 或 1px
                if sd.n_edges == 0 and not sd.paths:
                    continue
            ref = jpeg_meta.get(str(aliases[sid])) if sid in aliases else None
            if ref and (ref["w"], ref["h"]) != sd.bounds[2:]:
                ref = None
            if not ref and textures_only:
                ref = _scaled_jpeg(sd, jpeg_meta)
            if not ref and textures_only:
                ref = _lossless_surface(sd, bitmaps, stage_bounds, surfaces, pack_dir)
            if ref:
                tex_name, w, h = ref["tex"], ref["w"], ref["h"]
            else:
                cel = _export_indexed_cel(sd, bitmaps, pack_dir) if textures_only else None
                tex_name, w, h = cel or rasterize_shape(sd, bitmaps, name, pack_dir)
            if tex_name:
                shapes_tex[sid] = {"tex": tex_name, "w": w, "h": h,
                                   "bounds": list(sd.bounds)}
                if textures_only and not ref:
                    tiles = _point_jpeg_tile(sd, jpeg_meta) or _lossless_tiles(sd, bitmaps, tile_images, pack_dir)
                    if tiles:
                        shapes_tex[sid]["tiles"] = tiles
        except Exception as e:  # noqa: BLE001
            n_shape_fail += 1
            if verbose and n_shape_fail <= 4:
                print(f"  [gfx] shape {sid} tag {code} failed: {e}")

    timelines = export_timelines(doc)
    index = {
        "schema": "bvn-gfxpack/1",
        "id": name,
        "swf": source_name or _source_path(swf_path),
        "swf_sha256": sha,
        "stage": list(doc.stage.__dict__.values()) if hasattr(doc.stage, "__dict__") else
                 [doc.stage.x, doc.stage.y, doc.stage.w, doc.stage.h],
        "frame_rate": doc.frame_rate,
        "frame_count": doc.frame_count,
        "shapes": {str(k): v for k, v in shapes_tex.items()},
        "bitmaps": {**jpeg_meta, **export_lossless(bitmaps, doc.symbol_classes, pack_dir), **tile_images},
        "bitmap_lossless_count": sum(1 for b in bitmaps.values() if b.kind not in ("jpeg2", "jpeg3")),
        **timelines,
        "classMap": {str(k): v for k, v in doc.symbol_classes.items()},
        "stats": {
            "shape_total": len(raw_shapes), "shape_fail": n_shape_fail,
            "bitmap_total": len(bitmaps), "jpeg_total": len(jpeg_meta),
            "sprite_total": tag_stats[39] if textures_only else len(timelines['sprites']),
            "tag_counts": {str(k): v for k, v in tag_stats.items()},
        },
        "seconds": round(time.time() - t0, 2),
    }
    idx_path = os.path.join(out_dir, f"gfxpack_{name}.json")
    # 文档类（Root）从 ABC script trait 解析：用于把 symbol 与原生类绑定
    if bitmap_errors:
        index["stats"]["bitmap_errors"] = bitmap_errors
    if textures_only:
        index.update(textures_only=True, docClass=doc.class_of(0), docSymbolClass=doc.class_of(0), rootSprite=0)
    else:
        _add_document_class(index, doc, raw)
    with open(idx_path + ".tmp", "w", encoding="utf-8") as f:
        json.dump(index, f, ensure_ascii=False)
    os.replace(idx_path + ".tmp", idx_path)
    if verbose:
        print(f"gfxpack {name}: shapes {len(shapes_tex)}/{len(raw_shapes)} fail={n_shape_fail}, "
              f"jpegs={len(jpeg_meta)}, sprites={index['stats']['sprite_total']}, variants={len(timelines['variants'])}, "
              f"{time.time() - t0:.1f}s -> {idx_path}")
    return index


def _add_document_class(index, doc, raw):
    try:
        from compiler.avm2.abc_parser import parse_abc, iter_swf_abc
        blocks = iter_swf_abc(raw)
        doc_cls = ""
        if blocks:
            abc = parse_abc(blocks[0][1])
            for sc in reversed(abc.scripts):
                if sc:
                    for tr in sc.traits:
                        if tr.kind == 4 and tr.class_index < len(abc.instances):
                            doc_cls = abc.mn_qname(abc.instances[tr.class_index].name)
                            break
                    if doc_cls:
                        break
        # SWF 文档类：SymbolClass 中 symbol id == 0 的条目（Flash 规范）
        doc_sym_cls = ""
        if getattr(doc, "_doc_class", ""):
            doc_sym_cls = doc._doc_class
        if doc_sym_cls:
            doc_cls = doc_sym_cls
        index["docClass"] = doc_cls
        root_sid = 0
        if doc_sym_cls:
            root_sid = doc.root_sprite_id if hasattr(doc, "root_sprite_id") else 0
        index["rootSprite"] = root_sid
        index["docSymbolClass"] = doc_sym_cls
    except Exception:
        index["docClass"] = ""
        index["rootSprite"] = 0


if __name__ == "__main__":
    out = os.path.join(ROOT, "data", "gfxpack")
    os.makedirs(out, exist_ok=True)
    args = sys.argv[1:]
    if not args:
        import glob
        args = [
            "reference/swf_output_344/extracted/swf_output/assets/fighter/ichigo.swf",
            "reference/swf_output_344/extracted/swf_output/assets/effect.swf",
            "reference/swf_output_344/extracted/swf_output/assets/face.swf",
            "reference/OpenBleachVsNaruto/swf_source/#FighterTester/swfs/title.swf",
            "reference/OpenBleachVsNaruto/swf_source/#FighterTester/swfs/select.swf",
            "reference/OpenBleachVsNaruto/swf_source/#FighterTester/swfs/common_ui.swf",
            "reference/extracted_embedded/bin4.swf",
        ] + sorted(glob.glob("reference/swf_output_344/extracted/swf_output/assets/map/*.swf"))
    for a in args:
        build_gfx_pack(a, out)
