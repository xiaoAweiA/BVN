"""SWF 图形资源解析：DefineShape(1-4)、位图（DefineBitsLossless2/JPEG2/JPEG3）、DefineSprite 显示列表。

输出供 GPU 渲染使用的中间形式：
  - BitmapDef：编码字节（JPEG 原样）或 RGBA 原始像素（zlib 解压后）
  - ShapeDef：bounds + 填充/描边记录 + 路径（move/line/curve）→ 由栅格化器生成 RGBA 纹理
  - 显示列表：某 sprite 某帧的深度排序放置树（character_id, matrix, clip_depth, name）

纯字节解析，无第三方依赖。
"""
from __future__ import annotations

import struct
import zlib
from dataclasses import dataclass, field
from typing import Optional

from compiler.assets.bitmap_bake import unpremultiply


class GfxError(Exception):
    pass


class BR:
    """按位读取器（按位顺序 MSB first，与 SWF 规范一致）。"""

    __slots__ = ("b", "p", "bit")

    def __init__(self, b: bytes, p: int = 0):
        self.b = b
        self.p = p
        self.bit = 0

    def bits(self, n: int) -> int:
        v = 0
        for _ in range(n):
            if self.p >= len(self.b):
                raise GfxError("bit read past end")
            v = (v << 1) | ((self.b[self.p] >> (7 - self.bit)) & 1)
            self.bit += 1
            if self.bit == 8:
                self.bit = 0
                self.p += 1
        return v

    def sb(self, n: int) -> int:
        if n == 0:
            return 0
        v = self.bits(n)
        if v & (1 << (n - 1)):
            v -= 1 << n
        return v

    def align(self) -> None:
        if self.bit:
            self.bit = 0
            self.p += 1

    def u8(self) -> int:
        self.align()
        v = self.b[self.p]
        self.p += 1
        return v

    def u16(self) -> int:
        self.align()
        v = struct.unpack_from("<H", self.b, self.p)[0]
        self.p += 2
        return v

    def u32(self) -> int:
        self.align()
        v = struct.unpack_from("<I", self.b, self.p)[0]
        self.p += 4
        return v

    def bytes(self, n: int) -> bytes:
        self.align()
        v = self.b[self.p:self.p + n]
        if len(v) != n:
            raise GfxError("truncated bytes")
        self.p += n
        return v

    def rect(self) -> tuple[float, float, float, float]:
        nb = self.bits(5)
        xmin = self.sb(nb) / 20.0
        xmax = self.sb(nb) / 20.0
        ymin = self.sb(nb) / 20.0
        ymax = self.sb(nb) / 20.0
        self.align()
        return (xmin, ymin, xmax - xmin, ymax - ymin)

    def matrix(self) -> tuple[float, float, float, float, float, float]:
        """返回 (a,b,c,d,tx,ty)：x' = a*x + c*y + tx; y' = b*x + d*y + ty。"""
        a, b, c, d, tx, ty = 1.0, 0.0, 0.0, 1.0, 0.0, 0.0
        if self.bits(1):
            n = self.bits(5)
            a = self.sb(n) / 65536.0
            d = self.sb(n) / 65536.0
        if self.bits(1):
            n = self.bits(5)
            b = self.sb(n) / 65536.0
            c = self.sb(n) / 65536.0
        n = self.bits(5)
        tx = self.sb(n) / 20.0
        ty = self.sb(n) / 20.0
        self.align()
        return (a, b, c, d, tx, ty)


@dataclass
class ShapePath:
    """一条子路径（fill0/fill1/line 组合）。edges: ('M',x,y) / ('L',x,y) / ('Q',cx,cy,ax,ay)"""
    fill0: int = 0
    fill1: int = 0
    line: int = 0
    edges: list[tuple] = field(default_factory=list)


@dataclass
class FillStyle:
    kind: int = 0            # 0 solid, 0x10 linear, 0x12 radial, 0x13 focal radial, 0x40-43 bitmap
    color: int = 0           # RGBA packed (0xAARRGGBB)
    bitmap_id: int = 0
    matrix: tuple = (1, 0, 0, 1, 0, 0)
    gradient: list = field(default_factory=list)  # [(ratio, rgba), ...]
    focal: float = 0.0
    spread: int = 0          # 0 pad, 1 reflect, 2 repeat
    interpolation: int = 0   # 1 linear RGB


@dataclass
class LineStyle:
    width: float = 1.0
    color: int = 0           # RGBA
    fill: Optional[FillStyle] = None
    start_cap: int = 0
    end_cap: int = 0
    join: int = 0
    miter_limit: float = 3.
    no_close: bool = False


@dataclass
class ShapeDef:
    shape_id: int = 0
    bounds: tuple = (0.0, 0.0, 0.0, 0.0)     # x,y,w,h (px)
    edge_bounds: tuple = (0.0, 0.0, 0.0, 0.0)
    fills: list[FillStyle] = field(default_factory=list)
    lines: list[LineStyle] = field(default_factory=list)
    paths: list[ShapePath] = field(default_factory=list)   # 已合并成带 fill/line 的路径
    n_edges: int = 0
    non_zero_winding: bool = False  # DefineShape4.UsesFillWindingRule


def _parse_fill_style(r: BR, alpha: bool, code: int) -> FillStyle:
    t = r.u8()
    fs = FillStyle(kind=t)
    if t == 0x00:
        if alpha:
            rgba = r._fixed32_rgba()
            fs.color = rgba
        else:
            rgb = r._fixed24_rgb()
            fs.color = 0xFF000000 | rgb
    elif t in (0x10, 0x12, 0x13):
        fs.matrix = r.matrix()
        spread = r.bits(2)
        interp = r.bits(2)
        fs.spread = spread if spread in (1, 2) else 0
        fs.interpolation = int(interp == 1)
        n = r.bits(4)
        grads = []
        for _ in range(n):
            ratio = r.u8()
            if alpha:
                c = r._fixed32_rgba()
            else:
                c = 0xFF000000 | r._fixed24_rgb()
            grads.append((ratio, c))
        while r.bit:
            r.align()
            break
        r.align()
        if t == 0x13:
            fs.focal = struct.unpack("<h", r.bytes(2))[0] / 256.0
        fs.gradient = grads
    elif 0x40 <= t <= 0x43:
        fs.bitmap_id = r.u16()
        fs.matrix = r.matrix()
    else:
        raise GfxError(f"fill style type {t:#x}")
    return fs


def BR_GETTERS():
    def _fixed24_rgb(self) -> int:
        self.align()
        v = self.b[self.p:self.p + 3]
        if len(v) < 3:
            raise GfxError("rgb eof")
        self.p += 3
        return (v[0] << 24) | (v[1] << 16) | (v[2] << 8)  # 0xRRGGBBAA layout? no: we want 0xAARRGGBB below
    return _fixed24_rgb


def _read_rgb(r: BR) -> int:
    r.align()
    v = r.b[r.p:r.p + 3]
    if len(v) < 3:
        raise GfxError("rgb eof")
    r.p += 3
    return (0xFF << 24) | (v[0] << 16) | (v[1] << 8) | v[2]


def _read_rgba(r: BR) -> int:
    r.align()
    v = r.b[r.p:r.p + 4]
    if len(v) < 4:
        raise GfxError("rgba eof")
    r.p += 4
    return (v[3] << 24) | (v[0] << 16) | (v[1] << 8) | v[2]


# 注入 BR 辅助
BR._fixed24_rgb = _read_rgb
BR._fixed32_rgba = _read_rgba


def _parse_fill_array(r: BR, alpha: bool, code: int) -> list[FillStyle]:
    r.align()
    n = r.u8()
    if n == 0xFF and code != 2:
        n = r.u16()
    return [_parse_fill_style(r, alpha, code) for _ in range(n)]


def _parse_line_array(r: BR, code: int) -> list[LineStyle]:
    r.align()
    n = r.u8()
    if n == 0xFF and code != 2:
        n = r.u16()
    out = []
    alpha = code in (32, 83)
    for _ in range(n):
        ls = LineStyle()
        ls.width = r.u16() / 20.0
        if code == 83:
            # Only DefineShape4 has LINESTYLE2. The miter limit precedes
            # the optional fill. DefineShape3 carries just width and RGBA.
            flags = r.u8()
            end = r.u8()
            ls.start_cap = flags >> 6
            ls.end_cap = end & 3
            ls.no_close = bool(end & 4)
            ls.join = (flags >> 4) & 3
            has_fill = flags & 8
            if ls.join == 2:
                ls.miter_limit = r.u16() / 256.
            if has_fill:
                ls.fill = _parse_fill_style(r, True, code)
            else:
                ls.color = _read_rgba(r)
        else:
            ls.color = _read_rgba(r) if alpha else _read_rgb(r)
        out.append(ls)
    return out


def parse_shape(pay: bytes, code: int) -> ShapeDef:
    r = BR(pay, 0)
    sid = r.u16()
    bounds = r.rect()
    alpha = code in (32, 83)
    sd = ShapeDef(shape_id=sid, bounds=bounds)
    if code == 83:  # DefineShape4
        sd.edge_bounds = r.rect()
        sd.non_zero_winding = bool(r.u8() & 4)
    sd.fills = _parse_fill_array(r, alpha, code)
    sd.lines = _parse_line_array(r, code)
    r.align()
    nfb = r.bits(4)
    nlb = r.bits(4)

    # 解析 ShapeRecords，构造路径列表
    cur_x = cur_y = 0.0
    fill0 = fill1 = line = 0
    fill_base = line_base = 0
    paths: list[ShapePath] = []
    cur: Optional[ShapePath] = None
    n_edges = 0
    nrec = 0
    while True:
        nrec += 1
        if nrec > 1_000_000:
            raise GfxError("shape record limit")
        is_edge = r.bits(1)
        if not is_edge:
            flags = r.bits(5)
            if flags == 0:
                break
            if flags & 1:  # StateMoveTo
                mb = r.bits(5)
                cur_x = r.sb(mb) / 20.0
                cur_y = r.sb(mb) / 20.0
            if flags & 2:
                index = r.bits(nfb) if nfb else 0
                fill0 = fill_base + index if index else 0
            if flags & 4:
                index = r.bits(nfb) if nfb else 0
                fill1 = fill_base + index if index else 0
            if flags & 8:
                index = r.bits(nlb) if nlb else 0
                line = line_base + index if index else 0
            if flags & 16:
                # StateNewStyles resets the index space for subsequent records only.
                # Earlier edges must keep their own fill matrices (e.g. mirrored map tiles).
                fill_base, line_base = len(sd.fills), len(sd.lines)
                sd.fills.extend(_parse_fill_array(r, alpha, code))
                sd.lines.extend(_parse_line_array(r, code))
                r.align()
                nfb = r.bits(4)
                nlb = r.bits(4)
            if flags & 1 or cur is None or (cur.fill0, cur.fill1, cur.line) != (fill0, fill1, line):
                cur = ShapePath(fill0=fill0, fill1=fill1, line=line)
                cur.edges.append(("M", cur_x, cur_y))
                paths.append(cur)
            continue
        # edge
        if cur is None:
            cur = ShapePath(edges=[("M", cur_x, cur_y)])
            paths.append(cur)
        straight = r.bits(1)
        nb = r.bits(4) + 2
        if straight:
            gen = r.bits(1)
            if gen:
                dx = r.sb(nb) / 20.0
                dy = r.sb(nb) / 20.0
            else:
                vert = r.bits(1)
                if vert:
                    dx = 0.0
                    dy = r.sb(nb) / 20.0
                else:
                    dx = r.sb(nb) / 20.0
                    dy = 0.0
            cur_x += dx
            cur_y += dy
            cur.edges.append(("L", cur_x, cur_y))
        else:
            cx = cur_x + r.sb(nb) / 20.0
            cy = cur_y + r.sb(nb) / 20.0
            ax = cx + r.sb(nb) / 20.0
            ay = cy + r.sb(nb) / 20.0
            cur_x = ax
            cur_y = ay
            cur.edges.append(("Q", cx, cy, ax, ay))
        n_edges += 1
    sd.n_edges = n_edges

    # 合并：按 (fill0,fill1,line) 连续路径合并成 subpaths
    merged: list[ShapePath] = []
    for p in paths:
        if not p.edges:
            continue
        if merged and merged[-1].fill0 == p.fill0 and merged[-1].fill1 == p.fill1 and merged[-1].line == p.line:
            merged[-1].edges.extend(p.edges)
        else:
            merged.append(ShapePath(p.fill0, p.fill1, p.line, list(p.edges)))
    sd.paths = merged
    return sd


# ---- 位图 tag 解析 ---------------------------------------------------------

@dataclass
class BitmapDef:
    bitmap_id: int = 0
    kind: str = ""          # 'lossless2' | 'jpeg2' | 'jpeg3' | 'lossless'
    width: int = 0
    height: int = 0
    rgba: Optional[bytes] = None      # lossless2 解码后 RGBA
    jpeg: Optional[bytes] = None      # jpeg2/3 的 JPEG 字节
    alpha: Optional[bytes] = None     # jpeg3 解压后的 alpha 字节


def _unpremultiply_rgba(pixels: bytearray) -> None:
    """Convert SWF premultiplied colors to the straight RGBA used in PNGs."""
    if len(pixels) >= 4096 and unpremultiply(pixels):
        return
    alpha = pixels[3::4]
    if alpha.count(0) + alpha.count(255) == len(alpha):
        return
    for i in range(3, len(pixels), 4):
        a = pixels[i]
        if 0 < a < 255:
            for j in (i-3, i-2, i-1):
                pixels[j] = min(255, (pixels[j]*255 + a//2)//a)


def jpeg_alpha_pixels(rgba: bytes, alpha: Optional[bytes]) -> bytes:
    """Join a decoded JPEG3/4 image and its separately compressed alpha plane."""
    if alpha is None:
        return rgba
    if len(rgba) != len(alpha) * 4:
        raise GfxError("invalid JPEG alpha pixel count")
    out = bytearray(rgba)
    if len(out) >= 4096 and unpremultiply(out, alpha):
        return bytes(out)
    out[3::4] = alpha
    translucent = len(alpha) - alpha.count(0) - alpha.count(255)
    if not translucent:
        return bytes(out)
    # The SWF exporter multiplies RGB before JPEG compression. Chroma
    # subsampling and quantization can push channels above alpha, especially
    # near hard edges. Only treat the source as straight when large violations
    # (>1/4 of the channel range) affect more than 1/8 of translucent pixels.
    outliers = 0
    for i, a in enumerate(alpha):
        if 0 < a < 191:
            j = i * 4
            if max(rgba[j], rgba[j+1], rgba[j+2]) > a + 64:
                outliers += 1
                if outliers * 8 > translucent:
                    return bytes(out)
    _unpremultiply_rgba(out)
    return bytes(out)


def _palette_data(raw: bytes, w: int, h: int, channels: int) -> tuple[bytes, bytes]:
    stride = (w + 3) & ~3
    size = len(raw) - stride * h
    if size <= 0 or size > 256 * channels or size % channels:
        raise GfxError("invalid lossless palette")
    palette = raw[:size]
    if channels == 4:
        # AIR uses premultiplied palette entries too. Undo the multiplication
        # once per color. Keep compatibility with straight-color exporters
        # when a translucent entry cannot be premultiplied (a channel > A).
        if all(not 0 < a < 255 or max(r, g, b) <= a
               for r, g, b, a in struct.iter_unpack("4B", palette)):
            palette = bytearray(palette)
            _unpremultiply_rgba(palette)
    indices = raw[size:]
    if stride != w:
        indices = b"".join(indices[i:i+w] for i in range(0, len(indices), stride))
    return bytes(palette), indices


def indexed_bitmap(code: int, pay: bytes) -> Optional[tuple[bytes, bytes]]:
    """Return a straight RGBA palette and unpadded indices for a lossless cel."""
    if code not in (20, 36) or pay[2] != 3:
        return None
    w, h = struct.unpack_from("<HH", pay, 3)
    palette, indices = _palette_data(_inflate_auto(pay, 8), w, h, 4 if code == 36 else 3)
    if code == 20:
        palette = b"".join(palette[i:i+3] + b"\xff" for i in range(0, len(palette), 3))
    # For invalid indices use the original RGBA decoder's compatibility path.
    count = len(palette) // 4
    if count < 256 and indices.translate(None, bytes(range(count))):
        return None
    return palette, indices


def _palette_pixels(raw: bytes, w: int, h: int, channels: int) -> bytes:
    palette, indices = _palette_data(raw, w, h, channels)
    # bytes.translate maps an entire channel in C, including transparent margins.
    out = bytearray(w * h * 4)
    for c in range(channels):
        out[c::4] = indices.translate(palette[c::channels].ljust(256, raw[c:c+1]))
    if channels == 3:
        out[3::4] = b"\xff" * (w*h)
    return bytes(out)


def _argb_pixels(raw: bytes, w: int, h: int, alpha: bool) -> bytes:
    if len(raw) != w*h*4:
        raise GfxError("invalid lossless pixel count")
    out = bytearray(len(raw))
    for c in range(3):
        out[c::4] = raw[c+1::4]
    out[3::4] = raw[::4] if alpha else b"\xff" * (w*h)
    if alpha:
        _unpremultiply_rgba(out)
    return bytes(out)


def parse_bitmap_tag(code: int, pay: bytes) -> BitmapDef:
    b = BitmapDef()
    b.bitmap_id = struct.unpack_from("<H", pay, 0)[0]
    if code in (20, 36):
        fmt, w, h = struct.unpack_from("<BHH", pay, 2)
        b.kind = "lossless2" if code == 36 else "lossless"
        b.width, b.height = w, h
        raw = _inflate_auto(pay, 8 if fmt == 3 else 7)
        if fmt == 5:
            b.rgba = _argb_pixels(raw, w, h, code == 36)
        elif fmt == 3:
            b.rgba = _palette_pixels(raw, w, h, 4 if code == 36 else 3)
        elif fmt == 4 and code == 20:
            stride = (2*w + 3) & ~3
            if len(raw) != stride*h:
                raise GfxError("invalid lossless RGB555 pixel count")
            out = bytearray()
            # Measured on desktop AIR with each of the 32 channel levels.
            # Like the runtime decoder, preserve the repeats at 12 and 28.
            channel = (0, 15, 23, 31, 39, 47, 55, 63, 71, 79, 87, 95, 95, 111, 119, 127,
                       135, 143, 151, 159, 167, 175, 183, 191, 199, 207, 215, 223, 223, 239, 247, 255)
            for y in range(h):
                for (pixel,) in struct.iter_unpack(">H", raw[y*stride:y*stride+2*w]):
                    out.extend(channel[(pixel >> shift) & 31] for shift in (10, 5, 0))
                    out.append(255)
            b.rgba = bytes(out)
        else:
            raise GfxError(f"unsupported {b.kind} format {fmt}")
    elif code in (6, 21, 35, 90):
        b.kind = "jpeg2" if code in (6, 21) else "jpeg3"
        if code in (35, 90):
            off = struct.unpack_from("<I", pay, 2)[0]
            start = 6 if code == 35 else 8
            end = 6 + off if off else len(pay)
            if not start <= end <= len(pay):
                raise GfxError("invalid JPEG alpha offset")
            b.jpeg = pay[start:end]
            b.alpha = zlib.decompress(pay[end:]) if end < len(pay) else None
            # PNG and GIF encoded in a JPEG3/4 tag already carry transparency.
            # Some exporters append an empty zlib member after the image.
            if b.alpha == b"" and b.jpeg.startswith((b"\x89PNG\r\n\x1a\n", b"GIF87a", b"GIF89a")):
                b.alpha = None
        else:
            b.jpeg = pay[2:]
        b.width, b.height = _jpeg_size(b.jpeg)
    else:
        raise GfxError(f"bitmap tag {code} unsupported")
    return b


def _inflate_auto(pay: bytes, start: int = 7) -> bytes:
    """部分 SWF 在 tag 头后有 1 字节填充；自动尝试 7/8/6 偏移解 zlib。"""
    last = None
    for off in (start, start + 1, start - 1, 2):
        if off < 0 or off >= len(pay):
            continue
        try:
            return zlib.decompress(pay[off:])
        except Exception as e:  # noqa: BLE001
            last = e
    raise GfxError(f"zlib inflate failed: {last}")


def _jpeg_size(jpg: bytes) -> tuple[int, int]:
    if len(jpg)>=24 and jpg.startswith(b"\x89PNG\r\n\x1a\n") and jpg[12:16]==b"IHDR":
        return struct.unpack_from(">II",jpg,16)
    if len(jpg)>=10 and jpg.startswith((b"GIF87a",b"GIF89a")):
        return struct.unpack_from("<HH",jpg,6)
    i = 2
    n = len(jpg)
    while i + 4 <= n:
        if jpg[i] != 0xFF:
            i += 1
            continue
        m = jpg[i + 1]
        if m in (0xD8, 0xD9) or 0xD0 <= m <= 0xD7 or m == 0x01:
            i += 2
            continue
        if i + 4 > n:
            break
        ln = struct.unpack_from(">H", jpg, i + 2)[0]
        if m in (0xC0, 0xC1, 0xC2, 0xC3, 0xC5, 0xC6, 0xC7, 0xC9, 0xCA, 0xCB, 0xCD, 0xCE, 0xCF):
            h, w = struct.unpack_from(">HH", jpg, i + 5)
            return w, h
        i += 2 + ln
    return 0, 0


parse_bitmap_tag_lenient = parse_bitmap_tag
