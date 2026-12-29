"""SWF 容器/资源/时间轴解析（纯字节，无 XFL 依赖）。

实现目标（M1）：
  - FWS/CWS/ZWS 解压，严格校验长度
  - tags：DefineShape(2/3/4)、DefineSprite、PlaceObject2/3、RemoveObject2、
          FrameLabel、SymbolClass、ShowFrame、DoABC（透传给 ABC 解析器）
  - 时间轴模型：每帧 display list（depth→placement），带矩阵、名字
  - 几何：由 DefineShape 的 ShapeBounds 与实际放置矩阵计算本地/父坐标 AABB

矩阵/换算约定：
  - twips → pх： /20
  - 坐标系：Flash 的 y 向下，x 向右
  - 局部矩形 (x,y,w,h) 经矩阵 M 变换（只处理缩放+平移；旋转用 4 点变换求 AABB）
"""

from __future__ import annotations

import struct
import zlib
from dataclasses import dataclass, field, replace
from typing import Optional

from compiler.avm2.abc_parser import decode_abc_string

TWIPS = 20.0


class SwfError(Exception):
    pass


class BitReader:
    __slots__ = ("buf", "pos", "bit")

    def __init__(self, buf: bytes, pos: int = 0):
        self.buf = buf
        self.pos = pos
        self.bit = 0

    def read_bits(self, n: int) -> int:
        if n == 0:
            return 0
        v = 0
        for _ in range(n):
            if self.pos >= len(self.buf):
                raise SwfError("bit read past end")
            b = (self.buf[self.pos] >> (7 - self.bit)) & 1
            v = (v << 1) | b
            self.bit += 1
            if self.bit == 8:
                self.bit = 0
                self.pos += 1
        return v

    def read_signed(self, n: int) -> int:
        v = self.read_bits(n)
        if n and (v & (1 << (n - 1))):
            v -= 1 << n
        return v

    def align(self) -> None:
        if self.bit:
            self.bit = 0
            self.pos += 1

    def read_u30(self) -> int:
        self.align()
        return self._u30()

    def _u30(self) -> int:
        r = 0
        s = 0
        while True:
            b = self.buf[self.pos]
            self.pos += 1
            r |= (b & 0x7F) << s
            if not (b & 0x80):
                return r
            s += 7
            if s > 35:
                raise SwfError("u30 too long")

    def bytes_after(self) -> bytes:
        self.align()
        return self.buf[self.pos:]


@dataclass
class Rect:
    x: float = 0.0
    y: float = 0.0
    w: float = 0.0
    h: float = 0.0

    def empty(self) -> bool:
        return self.w <= 0 or self.h <= 0


@dataclass
class Matrix:
    a: float = 1.0
    b: float = 0.0
    c: float = 0.0
    d: float = 1.0
    tx: float = 0.0  # 像素
    ty: float = 0.0

    def apply(self, x: float, y: float) -> tuple[float, float]:
        return (self.a * x + self.c * y + self.tx, self.b * x + self.d * y + self.ty)


@dataclass
class Placement:
    depth: int = 0
    character_id: int = 0
    name: str = ""
    matrix: Matrix = field(default_factory=Matrix)
    clip_depth: int = 0
    has_name: bool = False
    has_matrix: bool = False
    has_character: bool = False
    blend_mode: int = 0
    visible: bool = True
    has_visible: bool = False
    has_opaque_bg: bool = False
    class_name: str = ""
    has_ct: bool = False
    ct: tuple = (1.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0)
    move: bool = False
    has_clip_depth: bool = False
    has_blend: bool = False
    ratio: int = 0
    has_ratio: bool = False


@dataclass
class Frame:
    index: int = 0  # 1-based
    display: dict[int, Placement] = field(default_factory=dict)  # depth -> placement snapshot


@dataclass
class Sprite:
    symbol_id: int = 0
    frame_count: int = 0
    frames: list[Frame] = field(default_factory=list)
    labels: dict[str, int] = field(default_factory=dict)  # name -> 1-based frame
    frame_labels: dict[int, list[str]] = field(default_factory=dict)


@dataclass
class ShapeDef:
    symbol_id: int = 0
    bounds: Rect = field(default_factory=Rect)  # 像素


@dataclass
class SwfDoc:
    version: int = 0
    frame_rate: float = 30.0
    frame_count: int = 0
    stage: Rect = field(default_factory=Rect)
    shapes: dict[int, ShapeDef] = field(default_factory=dict)
    sprites: dict[int, Sprite] = field(default_factory=dict)
    symbol_classes: dict[int, str] = field(default_factory=dict)  # symbol id -> class name
    abc_blocks: list[tuple[str, bytes]] = field(default_factory=list)
    top_frames: list[Frame] = field(default_factory=list)
    top_labels: dict[str, int] = field(default_factory=dict)
    tag_counts: dict[int, int] = field(default_factory=dict)
    binary_data: dict[int, bytes] = field(default_factory=dict)  # DefineBinaryData: id -> data

    # ---- 查询帮助 ----
    def class_of(self, symbol_id: int) -> str:
        return self.symbol_classes.get(symbol_id, "")

    def symbol_for_class_suffix(self, suffix: str) -> Optional[int]:
        for sid, cls in self.symbol_classes.items():
            if cls.endswith(suffix):
                return sid
        return None


# ---- 读取器 ------------------------------------------------------------------

class Reader:
    __slots__ = ("b", "p")

    def __init__(self, b: bytes, p: int = 0):
        self.b = b
        self.p = p

    def u8(self) -> int:
        v = self.b[self.p]
        self.p += 1
        return v

    def u16(self) -> int:
        v = struct.unpack_from("<H", self.b, self.p)[0]
        self.p += 2
        return v

    def u32(self) -> int:
        v = struct.unpack_from("<I", self.b, self.p)[0]
        self.p += 4
        return v

    def take(self, n: int) -> bytes:
        v = self.b[self.p:self.p + n]
        self.p += n
        return v

    def cstr(self) -> str:
        e = self.b.find(b"\x00", self.p)
        if e < 0:
            e = len(self.b)
        s = decode_abc_string(self.b[self.p:e])
        self.p = e + 1
        return s

    def skip_rect(self) -> Rect:
        br = BitReader(self.b, self.p)
        nb = br.read_bits(5)
        xmin = br.read_signed(nb) / TWIPS
        xmax = br.read_signed(nb) / TWIPS
        ymin = br.read_signed(nb) / TWIPS
        ymax = br.read_signed(nb) / TWIPS
        br.align()
        self.p = br.pos
        return Rect(xmin, ymin, xmax - xmin, ymax - ymin)

    def skip_matrix(self) -> Matrix:
        br = BitReader(self.b, self.p)
        m = Matrix()
        if br.read_bits(1):  # hasScale
            n = br.read_bits(5)
            m.a = br.read_signed(n) / 65536.0
            m.d = br.read_signed(n) / 65536.0
        if br.read_bits(1):  # hasRotate
            n = br.read_bits(5)
            m.b = br.read_signed(n) / 65536.0
            m.c = br.read_signed(n) / 65536.0
        n = br.read_bits(5)
        m.tx = br.read_signed(n) / TWIPS
        m.ty = br.read_signed(n) / TWIPS
        br.align()
        self.p = br.pos
        return m

    def skip_cxform_full(self, with_alpha: bool = False):
        br = BitReader(self.b, self.p)
        has_add = br.read_bits(1)
        has_mult = br.read_bits(1)
        n = br.read_bits(4)
        mr = mg = mb = ma = 1.0
        ar = ag = ab = aa = 0.0
        if has_mult:
            mr = br.read_signed(n) / 256.0
            mg = br.read_signed(n) / 256.0
            mb = br.read_signed(n) / 256.0
            if with_alpha:
                ma = br.read_signed(n) / 256.0
        if has_add:
            ar = br.read_signed(n) / 256.0
            ag = br.read_signed(n) / 256.0
            ab = br.read_signed(n) / 256.0
            if with_alpha:
                aa = br.read_signed(n) / 256.0
        br.align()
        self.p = br.pos
        return (mr, mg, mb, ma, ar, ag, ab, aa)

    def skip_cxform(self, with_alpha: bool = False) -> None:
        br = BitReader(self.b, self.p)
        has_add = br.read_bits(1)
        has_mult = br.read_bits(1)
        n = br.read_bits(4)
        if has_mult:
            for _ in range(4 if with_alpha else 3):
                br.read_signed(n)
        if has_add:
            for _ in range(4 if with_alpha else 3):
                br.read_signed(n)
        br.align()
        self.p = br.pos

    def skip_filter_list(self) -> None:
        n = self.u8()
        for _ in range(n):
            fid = self.u8()
            if fid in (4, 7):  # GradientGlow, GradientBevel
                colors = self.u8()
                self.p += 19 + 5 * colors
            elif fid == 5:  # Convolution
                cols, rows = self.u8(), self.u8()
                self.p += 13 + 4 * cols * rows
            elif fid in (0, 1, 2, 3, 6):
                self.p += {0: 23, 1: 9, 2: 15, 3: 27, 6: 80}[fid]
            else:
                raise SwfError(f"unknown filter id {fid}")

    def skip_clip_actions(self, swf_version: int) -> None:
        # ClipActions: Reserved(16) AllEventFlags(16/32) then event records
        self.u16()  # reserved
        if swf_version >= 6:
            self.u32()  # all event flags
        else:
            self.u16()
        while True:
            if swf_version >= 6:
                flags = self.u32()
            else:
                flags = self.u16()
            if flags == 0:
                break
            # event type in low bits; if key press (2), 1 byte key code
            etype = flags & 0x000F if swf_version < 6 else (flags >> 0) & 0x1F
            if flags & 0x00020000 and swf_version >= 6:
                self.u8()
            # action block: records until 0
            _skip_action_records(self)

    def skip_file_attrs(self) -> None:
        self.p += 4


def _skip_action_records(r: Reader) -> None:
    """旧 DoAction 的动作记录序列（AVM1），不执行，只需跳过。"""
    while r.p < len(r.b):
        code = r.u8()
        if code == 0:
            return
        ln = r.u16()
        r.p += ln


def _skip_doactions(r: Reader) -> None:
    _skip_action_records(r)


# ---- 标签解析 -----------------------------------------------------------------

def parse_place2(pay: bytes) -> Placement:
    r = Reader(pay)
    flags = r.u8()
    p = Placement()
    p.depth = r.u16()
    has_cls = bool(flags & 0x02)
    has_matrix = bool(flags & 0x04)
    has_cx = bool(flags & 0x08)
    has_ratio = bool(flags & 0x10)
    has_name = bool(flags & 0x20)
    p.move = bool(flags & 0x01)
    if has_cls:
        p.character_id = r.u16()
        p.has_character = True
    if has_matrix:
        p.matrix = r.skip_matrix()
        p.has_matrix = True
    if has_cx:
        p.ct = r.skip_cxform_full(True)   # PlaceObject2 的颜色变换是 CXFORMWITHALPHA（含 alpha 4 项）
        p.has_ct = True
    if has_ratio:
        p.has_ratio = True
        p.ratio = r.u16()
    if has_name:
        p.name = r.cstr()
        p.has_name = True
    if flags & 0x40:
        p.has_clip_depth = True
        p.clip_depth = r.u16()
    return p


def parse_place3(pay: bytes) -> Placement:
    """PlaceObject3（SWF 8+）：16 位标志位（高位在前）：
       bit15 clipActions, 14 hasClipDepth, 13 hasName, 12 hasRatio, 11 hasColorTransform,
       bit10 hasMatrix, 9 hasCharacter, 8 move, 7 reserved, 6 opaqueBackground,
       5 hasVisible, 4 hasImage, 3 hasClassName, 2 hasCacheAsBitmap, 1 hasBlendMode, 0 hasFilterList
    （依据 reference/ffdec PlaceObject3Tag.java 逐位核对；旧实现把字节序/位序读错，
     导致 Forest 顶层 line_*/floor/p1/p2 名称丢失、floor 子元件层级丢失。）"""
    r = Reader(pay)
    flags = (pay[0] << 8) | (pay[1] if len(pay) > 1 else 0)
    r.p = 2
    p = Placement()
    has_clip_actions = bool(flags & 0x8000)
    has_clip = bool(flags & 0x4000)
    has_name = bool(flags & 0x2000)
    has_ratio = bool(flags & 0x1000)
    has_cx = bool(flags & 0x0800)
    has_matrix = bool(flags & 0x0400)
    has_cls = bool(flags & 0x0200)
    p.has_opaque_bg = bool(flags & 0x0040)
    has_visible = bool(flags & 0x0020)
    has_class_name = bool(flags & 0x0008)
    has_cache_bmp = bool(flags & 0x0004)
    has_blend = bool(flags & 0x0002)
    has_filter = bool(flags & 0x0001)
    p.move = bool(flags & 0x0100)
    p.depth = r.u16()
    # AIR reads the optional string only if HasClassName is set. A direct
    # HasImage placement can begin with a printable ID and a long matrix.
    if has_class_name:
        p.class_name = r.cstr()
    if has_cls:
        p.character_id = r.u16()
        p.has_character = True
    if has_matrix:
        p.matrix = r.skip_matrix()
        p.has_matrix = True
    if has_cx:
        p.ct = r.skip_cxform_full(True)
        p.has_ct = True
    if has_ratio:
        p.has_ratio = True
        p.ratio = r.u16()
    if has_name:
        p.name = r.cstr()
        p.has_name = True
    if has_clip:
        p.has_clip_depth = True
        p.clip_depth = r.u16()
    if has_filter:
        r.skip_filter_list()
    if has_blend:
        p.has_blend = True
        p.blend_mode = r.u8()
    if has_cache_bmp:
        r.u8()
    if has_visible:
        v = r.u8()
        p.visible = (v != 0)
        p.has_visible = True
    if p.has_opaque_bg:
        r.u32()
    if has_clip_actions:
        r.skip_clip_actions(10)
    return p


def _parse_sprite_body(pay: bytes, doc: SwfDoc, swf_version: int, depth_limit: int = 8):
    """解析 DefineSprite 的 body：id, frameCount, tags。"""
    r = Reader(pay)
    sid = r.u16()
    frame_count = r.u16()
    sp = Sprite(symbol_id=sid, frame_count=frame_count)
    _walk_tags(r.b[r.p:], doc, swf_version, sprite=sp, depth_limit=depth_limit)
    return sp


def _walk_tags(buf: bytes, doc: SwfDoc, swf_version: int, sprite: Optional[Sprite] = None,
               depth_limit: int = 0) -> None:
    """遍历 tag 流（顶层或 sprite 内）。"""
    p = 0
    cur_display: dict[int, Placement] = {}
    frame_no = 0
    is_top = sprite is None
    while p + 2 <= len(buf):
        th = struct.unpack_from("<H", buf, p)[0]
        p += 2
        code = th >> 6
        ln = th & 63
        if ln == 63:
            if p + 4 > len(buf):
                raise SwfError("truncated long tag")
            ln = struct.unpack_from("<I", buf, p)[0]
            p += 4
        if p + ln > len(buf):
            raise SwfError(f"tag {code} len {ln} overruns buffer")
        pay = buf[p:p + ln]
        p += ln
        doc.tag_counts[code] = doc.tag_counts.get(code, 0) + 1

        if code == 0:  # End
            if sprite is not None and not sprite.frames:
                frame_no += 1
                sprite.frames.append(Frame(index=frame_no, display=dict(cur_display)))
            elif is_top and len(doc.top_frames) < frame_no and frame_no > 0:
                pass
            break
        elif code == 1:  # ShowFrame
            frame_no += 1
            if sprite is not None:
                sprite.frames.append(Frame(index=frame_no, display=dict(cur_display)))
            else:
                doc.top_frames.append(Frame(index=frame_no, display=dict(cur_display)))
        elif code in (2, 22, 32, 83):  # DefineShape*
            r = Reader(pay)
            cid = r.u16()
            bounds = r.skip_rect()
            doc.shapes[cid] = ShapeDef(symbol_id=cid, bounds=bounds)
        elif code == 39:  # DefineSprite
            if depth_limit < 2:
                sp = _parse_sprite_body(pay, doc, swf_version, depth_limit + 1)
                doc.sprites[sp.symbol_id] = sp
        elif code == 26:  # PlaceObject2
            pl = parse_place2(pay)
            _apply_placement(cur_display, pl)
        elif code in (70, 94):  # PlaceObject3/4
            pl = parse_place3(pay)
            _apply_placement(cur_display, pl)
        elif code == 28:  # RemoveObject2
            depth = struct.unpack_from("<H", pay, 0)[0]
            cur_display.pop(depth, None)
        elif code == 5:  # RemoveObject (v1)
            if len(pay) >= 4:
                cur_display.pop(struct.unpack_from("<H", pay, 2)[0], None)
        elif code == 4:  # PlaceObject (v1)
            if len(pay) >= 5:
                pl = Placement()
                pl.character_id = struct.unpack_from("<H", pay, 0)[0]
                pl.has_character = True
                pl.depth = struct.unpack_from("<H", pay, 2)[0]
                r2 = Reader(pay, 4)
                pl.matrix = r2.skip_matrix()
                pl.has_matrix = True
                if r2.p < len(pay):
                    pl.ct = r2.skip_cxform_full(False)
                    pl.has_ct = True
                cur_display[pl.depth] = pl
        elif code == 43:  # FrameLabel
            name = decode_abc_string(pay.split(b"\x00")[0])
            if sprite is not None:
                sprite.labels[name] = frame_no + 1
                sprite.frame_labels.setdefault(frame_no + 1, []).append(name)
            else:
                doc.top_labels[name] = frame_no + 1
        elif code == 76:  # SymbolClass
            r = Reader(pay)
            n = r.u16()
            for _ in range(n):
                cid = r.u16()
                nm = r.cstr()
                if cid and nm:
                    doc.symbol_classes[cid] = nm
                elif cid == 0 and nm:
                    # SymbolClass 中 symbol id 0 = 文档类（MainTimeline）
                    doc.symbol_classes[0] = nm
                    setattr(doc, "_doc_class", nm)
        elif code == 56:  # ExportAssets
            r = Reader(pay)
            n = r.u16()
            for _ in range(n):
                cid = r.u16()
                nm = r.cstr()
                if cid and nm:
                    doc.symbol_classes.setdefault(cid, nm)
        elif code == 82:  # DoABC
            end = pay.find(b"\x00", 4)
            nm = decode_abc_string(pay[4:end])
            doc.abc_blocks.append((nm, pay[end + 1:]))
        elif code == 87:  # DefineBinaryData
            # u16 characterId, u32 reserved, then raw data（内嵌 SWF 等字节）
            if len(pay) >= 6:
                cid = struct.unpack_from("<H", pay, 0)[0]
                doc.binary_data[cid] = pay[6:]
        elif code == 14:  # DefineSound / misc -> skip
            pass
        elif code in (9, 69, 86, 45, 65, 77):  # metadata/background/scene/scripts limits
            pass
        elif code == 12:  # old DoAction (AVM1) - skip
            pass
        elif code == 59:  # DoInitAction - skip
            pass
        elif code in (20, 21, 35, 36, 90, 6):  # images / DefineBitsLossless etc -> skip
            pass
        elif code in (4, 5, 54):  # PlaceObject (v1), RemoveObject
            pass
        elif code in (10, 11, 33, 34, 37, 46, 48, 75, 84, 88):  # fonts/text/morph -> skip
            pass
        elif code in (24, 25):  # Protect
            pass


def _apply_placement(display: dict[int, Placement], pl: Placement) -> None:
    cur = display.get(pl.depth)
    if cur is None or not pl.move:
        display[pl.depth] = pl
        return
    # ShowFrame snapshots share unchanged entries. Never mutate a placement
    # referenced by earlier frames when a later tag moves this depth.
    cur = replace(cur)
    display[pl.depth] = cur
    if pl.has_character:
        cur.character_id = pl.character_id
        cur.has_character = True
        cur.name = ""
        cur.has_name = False
    if pl.has_matrix:
        cur.matrix = pl.matrix
        cur.has_matrix = True
    if pl.has_name:
        cur.name = pl.name
        cur.has_name = True
    if pl.has_clip_depth:
        cur.clip_depth = pl.clip_depth
        cur.has_clip_depth = True
    if pl.has_ratio:
        cur.ratio = pl.ratio
        cur.has_ratio = True
    if pl.has_visible:
        cur.visible = pl.visible
        cur.has_visible = True
    if pl.has_ct:
        cur.ct = pl.ct
        cur.has_ct = True
    if pl.has_blend:
        cur.blend_mode = pl.blend_mode
        cur.has_blend = True


# ---- 顶层入口 ------------------------------------------------------------------

def decompress_swf(data: bytes) -> tuple[int, bytes]:
    if len(data) < 8:
        raise SwfError("truncated SWF header")
    sig = data[:3]
    ver = data[3]
    if sig == b"FWS":
        return ver, data[8:]
    if sig == b"CWS":
        # Match the movie loader and ABC reader for authoring tools that
        # omit only the trailer. A short body or corrupt checksum is invalid.
        stream = zlib.decompressobj()
        body = stream.decompress(memoryview(data)[8:]) + stream.flush()
        if not stream.eof and len(body) + 8 != struct.unpack_from("<I", data, 4)[0]:
            raise SwfError("truncated CWS payload")
        return ver, body
    if sig == b"ZWS":
        # sig(3)+ver(1)+uncompressed_len(4)+compressed_len(4)+5B props+stream
        import lzma
        ulen = struct.unpack_from("<I", data, 4)[0]
        clen = struct.unpack_from("<I", data, 8)[0]
        props = data[12:17]
        p0 = props[0]
        pb = p0 // 45
        rest = p0 % 45
        lp = rest // 9
        lc = rest % 9
        ds = struct.unpack_from("<I", props, 1)[0]
        flt = {"id": lzma.FILTER_LZMA1, "dict_size": max(4096, ds), "lc": lc, "lp": lp, "pb": pb}
        payload = data[17:17 + clen] if clen else data[17:]
        body = lzma.decompress(payload, format=lzma.FORMAT_RAW, filters=[flt])
        if len(body) > ulen:
            body = body[:ulen]
        return ver, body
    raise SwfError("not a SWF file")


def parse_swf(data: bytes) -> SwfDoc:
    ver, body = decompress_swf(data)
    r = Reader(body)
    stage = r.skip_rect()
    frame_rate = r.u16() / 256.0
    frame_count = r.u16()
    doc = SwfDoc(version=ver, frame_rate=frame_rate, frame_count=frame_count, stage=stage)
    _walk_tags(body[r.p:], doc, ver)
    return doc


# ---- 几何：时间轴 AABB ---------------------------------------------------------

def _transform_rect(m: Matrix, rc: Rect) -> Rect:
    pts = [m.apply(rc.x, rc.y), m.apply(rc.x + rc.w, rc.y),
           m.apply(rc.x, rc.y + rc.h), m.apply(rc.x + rc.w, rc.y + rc.h)]
    xs = [p[0] for p in pts]
    ys = [p[1] for p in pts]
    return Rect(min(xs), min(ys), max(xs) - min(xs), max(ys) - min(ys))


def sprite_bounds(doc: SwfDoc, sprite_id: int, frame: int,
                  _seen: Optional[set] = None) -> Optional[Rect]:
    """某个 sprite 在给定 1-based 帧的局部 AABB（遍历整个 display list）。"""
    sp = doc.sprites.get(sprite_id)
    if sp is None or not sp.frames:
        return None
    frame = max(1, min(frame, len(sp.frames)))
    fr = sp.frames[frame - 1]
    if _seen is None:
        _seen = set()
    if sprite_id in _seen:
        return None
    _seen = _seen | {sprite_id}
    out: Optional[Rect] = None
    for depth in sorted(fr.display):
        pl = fr.display[depth]
        b = None
        if pl.character_id in doc.shapes:
            b = doc.shapes[pl.character_id].bounds
        elif pl.character_id in doc.sprites:
            b = sprite_bounds(doc, pl.character_id, 1, _seen)
        if b is None:
            continue
        tb = _transform_rect(pl.matrix, b)
        if out is None:
            out = tb
        else:
            x0 = min(out.x, tb.x)
            y0 = min(out.y, tb.y)
            x1 = max(out.x + out.w, tb.x + tb.w)
            y1 = max(out.y + out.h, tb.y + tb.h)
            out = Rect(x0, y0, x1 - x0, y1 - y0)
    return out


def named_elements(doc: SwfDoc, sprite_id: int):
    """列出 sprite 时间轴上所有命名的 placement（按名字聚合区间与矩阵）。"""
    sp = doc.sprites.get(sprite_id)
    if sp is None:
        return {}
    out: dict[str, list[dict]] = {}
    for fr in sp.frames:
        for depth, pl in fr.display.items():
            if not pl.has_name or not pl.name:
                continue
            b = None
            if pl.character_id in doc.shapes:
                b = doc.shapes[pl.character_id].bounds
            elif pl.character_id in doc.sprites:
                b = sprite_bounds(doc, pl.character_id, 1)
            if b is None:
                continue
            tb = _transform_rect(pl.matrix, b)
            out.setdefault(pl.name, []).append({
                "frame": fr.index,
                "character_id": pl.character_id,
                "rect": (round(tb.x, 4), round(tb.y, 4), round(tb.w, 4), round(tb.h, 4)),
            })
    return out


if __name__ == "__main__":
    import sys
    path = sys.argv[1] if len(sys.argv) > 1 else (
        "reference/swf_output_344/extracted/swf_output/assets/fighter/ichigo.swf")
    doc = parse_swf(open(path, "rb").read())
    print(f"SWF v{doc.version} {doc.frame_rate}fps frames={doc.frame_count} stage=({doc.stage.x:.0f},{doc.stage.y:.0f},{doc.stage.w:.0f},{doc.stage.h:.0f})")
    print(f"shapes={len(doc.shapes)} sprites={len(doc.sprites)} classes={len(doc.symbol_classes)} abc={len(doc.abc_blocks)}")
    print("top labels:", doc.top_labels)
    for sid, cls in sorted(doc.symbol_classes.items(), key=lambda kv: kv[1]):
        if "mc_0059" in cls or "MainTimeline" in cls:
            print(" ", sid, cls)
    sid = doc.symbol_for_class_suffix("mc_0059_1")
    if sid:
        sp = doc.sprites[sid]
        print("mc_0059_1 frames:", len(sp.frames), "labels:", list(sp.labels.items())[:6])
        ne = named_elements(doc, sid)
        for name in ("k1atm", "bdmn"):
            if name in ne:
                print(name, "first entries:", ne[name][:3])
