"""AVM2 ABC 字节码解析器（纯 Python，零第三方依赖）。

输入：SWF 中 DoABC 标签里的 ABC 载荷（或整个 SWF 文件，自动抽取全部 DoABC）。
输出：结构化的 AbcFile，包括常量池、MethodInfo、Instance/Class/Script、Traits、MethodBody。

布局依据：Adobe avmplus `core/AbcParser.cpp` 与 `core/ActionBlockConstants.h`
（已放在 reference/avmplus 供核对）。注意所有 ABC 常量池/方法/类/脚本数组为 1-based。
"""

from __future__ import annotations

import struct
import zlib
from dataclasses import dataclass, field
from typing import Any, Callable

# ---- Trait 常量（ActionBlockConstants.h）-----------------------------------

TRAIT_SLOT = 0x00
TRAIT_METHOD = 0x01
TRAIT_GETTER = 0x02
TRAIT_SETTER = 0x03
TRAIT_CLASS = 0x04
TRAIT_FUNCTION = 0x05
TRAIT_CONST = 0x06
TRAIT_KIND_MASK = 0x0F

ATTR_FINAL = 0x10
ATTR_OVERRIDE = 0x20
ATTR_METADATA = 0x40

# ---- Multiname 常量 ---------------------------------------------------------

KIND_QNAME = 0x07
KIND_QNAME_A = 0x0D
KIND_RT_QNAME = 0x0F
KIND_RT_QNAME_A = 0x10
KIND_RT_QNAME_L = 0x11
KIND_RT_QNAME_LA = 0x12
KIND_MULTINAME = 0x09
KIND_MULTINAME_A = 0x0E
KIND_MULTINAME_L = 0x1B
KIND_MULTINAME_LA = 0x1C
KIND_TYPENAME = 0x1D


class AbcError(Exception):
    pass


class Reader:
    def __init__(self, data: bytes, pos: int = 0):
        self.d = data
        self.p = pos

    def u8(self) -> int:
        v = self.d[self.p]
        self.p += 1
        return v

    def u16(self) -> int:
        v = struct.unpack_from("<H", self.d, self.p)[0]
        self.p += 2
        return v

    def u30(self) -> int:
        result = 0
        shift = 0
        while True:
            b = self.d[self.p]
            self.p += 1
            result |= (b & 0x7F) << shift
            if not (b & 0x80):
                return result
            shift += 7
            if shift > 35:
                raise AbcError("u30 too long")

    def s32(self) -> int:
        # avmplus AbcParser::readS32：可变长、带符号扩展
        b0 = self.u8()
        if not (b0 & 0x80):
            return b0
        b1 = self.u8()
        r = (b0 & 0x7F) | (b1 << 7)
        if not (r & 0x4000):
            return r
        b2 = self.u8()
        r = (r & 0x3FFF) | (b2 << 14)
        if not (r & 0x200000):
            return r
        b3 = self.u8()
        r = (r & 0x1FFFFF) | (b3 << 21)
        if not (r & 0x10000000):
            return r
        b4 = self.u8()
        # Only four payload bits remain. Python's arbitrary precision
        # otherwise turns negative int constants into large positives.
        value = (r & 0x0FFFFFFF) | ((b4 & 15) << 28)
        return value - 0x100000000 if value & 0x80000000 else value

    def bytes(self, n: int) -> bytes:
        b = self.d[self.p:self.p + n]
        self.p += n
        return b

    def u8_array(self) -> bytes:
        n = self.u30()
        return self.bytes(n)


@dataclass
class MethodInfo:
    param_count: int = 0
    return_type: int = 0
    param_types: list[int] = field(default_factory=list)
    name: int = 0
    flags: int = 0
    options: list[tuple[int, int]] = field(default_factory=list)  # (value_index, value_kind)
    param_names: list[int] = field(default_factory=list)


@dataclass
class MethodBody:
    method_index: int = 0
    max_stack: int = 0
    local_count: int = 0
    init_scope_depth: int = 0
    max_scope_depth: int = 0
    code: bytes = b""
    exceptions: list[dict[str, int]] = field(default_factory=list)
    traits: list["Trait"] = field(default_factory=list)


@dataclass
class Trait:
    name: int = 0
    kind: int = 0
    attr: int = 0
    type_name: int = 0
    slot_id: int = 0
    vindex: int = 0
    vkind: int = 0
    class_index: int = 0
    method_index: int = 0
    metadata: list[int] = field(default_factory=list)


@dataclass
class InstanceInfo:
    name: int = 0
    super_name: int = 0
    flags: int = 0
    protected_ns: int = 0
    interfaces: list[int] = field(default_factory=list)
    init_method: int = 0
    traits: list[Trait] = field(default_factory=list)


@dataclass
class ClassInfo:
    init_method: int = 0
    traits: list[Trait] = field(default_factory=list)


@dataclass
class ScriptInfo:
    init_method: int = 0
    traits: list[Trait] = field(default_factory=list)


@dataclass
class AbcFile:
    minor: int = 0
    major: int = 0
    integers: list[int] = field(default_factory=list)
    uints: list[int] = field(default_factory=list)
    doubles: list[float] = field(default_factory=list)
    floats: list[float] = field(default_factory=list)
    float4s: list[tuple] = field(default_factory=list)
    strings: list[str] = field(default_factory=list)
    namespaces: list[tuple[int, int]] = field(default_factory=list)
    ns_sets: list[list[int]] = field(default_factory=list)
    multinames: list[dict[str, Any] | None] = field(default_factory=list)
    methods: list[MethodInfo | None] = field(default_factory=list)
    metadata: list[dict[str, Any] | None] = field(default_factory=list)
    instances: list[InstanceInfo | None] = field(default_factory=list)
    classes: list[ClassInfo | None] = field(default_factory=list)
    scripts: list[ScriptInfo | None] = field(default_factory=list)
    method_bodies: list[MethodBody | None] = field(default_factory=list)
    raw: bytes = b""

    # ---- 名字辅助 ----
    def str_at(self, idx: int) -> str:
        if 0 <= idx < len(self.strings):
            v = self.strings[idx]
            return v if isinstance(v, str) else ""
        return ""

    def mn_at(self, idx: int) -> dict[str, Any]:
        if 0 <= idx < len(self.multinames) and self.multinames[idx]:
            return self.multinames[idx]  # type: ignore[return-value]
        return {"kind": KIND_QNAME, "ns": 0, "name": 0}

    def mn_name(self, idx: int) -> str:
        return self.str_at(self.mn_at(idx).get("name", 0))

    def mn_qname(self, idx: int) -> str:
        mn = self.mn_at(idx)
        if mn.get("kind") == KIND_TYPENAME:
            return self.mn_qname(mn.get("qname", 0))
        name = self.str_at(mn.get("name", 0))
        ns = mn.get("ns", 0)
        if 0 <= ns < len(self.namespaces):
            ns_kind, ns_name_idx = self.namespaces[ns]
            ns_name = self.str_at(ns_name_idx)
            if ns_name:
                return ns_name + ":" + name
        return name


def _method_headers(data: bytes) -> tuple[Reader, AbcFile]:
    r = Reader(data)
    abc = AbcFile(raw=data)
    abc.minor = r.u16()
    abc.major = r.u16()
    _parse_constant_pool(r, abc)
    _parse_methods(r, abc)
    return r, abc


def abc_methods(data: bytes) -> list[MethodInfo]:
    """Read method_info flags without materializing bodies or traits."""
    return _method_headers(data)[1].methods


def parse_abc(data: bytes) -> AbcFile:
    r, abc = _method_headers(data)
    _parse_metadata(r, abc)
    _parse_instances_classes(r, abc)
    _parse_scripts(r, abc)
    _parse_method_bodies(r, abc)
    return abc


def decode_abc_string(raw: bytes) -> str:
    """Decode a length-delimited AVM2 constant, including older encoders.

    The VM consumes a single bad byte as a character and then resumes at
    the very next byte. Replacement decoding collapses distinct QNames,
    including method names and fields in the same class. Keep the normal
    path in the built-in UTF-8 decoder.
    """
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError:
        pass
    result = []
    i = 0
    while i < len(raw):
        lead = raw[i]
        n = 4 if lead >= 0xf0 else 3 if lead >= 0xe0 else 2 if lead >= 0xc0 else 1
        if n > 1 and i + n <= len(raw):
            value = lead & (0x7f >> n)
            for j in range(i + 1, i + n):
                if raw[j] & 0xc0 != 0x80:
                    break
                value = (value << 6) | (raw[j] & 63)
            else:
                if value >= (0, 0, 0x80, 0x800, 0x10000)[n]:
                    # Older exporters can store a pair of UTF-16 code units.
                    if (0xd800 <= value <= 0xdbff and i + 6 <= len(raw)
                            and raw[i+3] == 0xed and 0xb0 <= raw[i+4] <= 0xbf
                            and raw[i+5] & 0xc0 == 0x80):
                        low = ((raw[i+4] & 15) << 6) | (raw[i+5] & 63)
                        value = 0x10000 + ((value - 0xd800) << 10) + low
                        n = 6
                    if not 0xd800 <= value <= 0xdfff:
                        # AIR's non-strict four-byte decoder emits two
                        # ten-bit UTF-16 payloads, including for F8..FF.
                        if value > 0x10ffff:
                            value = 0x10000 + ((value - 0x10000) & 0xfffff)
                        result.append(chr(value))
                        i += n
                        continue
        result.append(chr(lead))
        i += 1
    return "".join(result)


def _parse_constant_pool(r: Reader, abc: AbcFile) -> None:
    n = r.u30()
    abc.integers = [0] + [r.s32() for _ in range(max(0, n - 1))]
    n = r.u30()
    abc.uints = [0] + [r.s32() & 0xffffffff for _ in range(max(0, n - 1))]
    n = r.u30()
    abc.doubles = [0.0] + [struct.unpack("<d", r.bytes(8))[0] for _ in range(max(0, n - 1))]
    n = r.u30()
    if (abc.major, abc.minor) >= (47, 16):
        abc.floats = [float("nan")] + [struct.unpack("<f", r.bytes(4))[0] for _ in range(max(0, n - 1))]
        n = r.u30()
        abc.float4s = [(float("nan"),) * 4] + [struct.unpack("<4f", r.bytes(16)) for _ in range(max(0, n - 1))]
        n = r.u30()
    abc.strings = [""] + [decode_abc_string(r.u8_array()) for _ in range(max(0, n - 1))]
    n = r.u30()
    abc.namespaces = [(0, 0)] + [(r.u8(), r.u30()) for _ in range(max(0, n - 1))]
    n = r.u30()
    abc.ns_sets = [[]] + [[r.u30() for _ in range(r.u30())] for _ in range(max(0, n - 1))]
    n = r.u30()
    abc.multinames = [None]
    for _ in range(max(0, n - 1)):
        kind = r.u8()
        mn: dict[str, Any] = {"kind": kind}
        if kind in (KIND_QNAME, KIND_QNAME_A):
            mn["ns"] = r.u30()
            mn["name"] = r.u30()
        elif kind in (KIND_RT_QNAME, KIND_RT_QNAME_A):
            mn["name"] = r.u30()
        elif kind in (KIND_RT_QNAME_L, KIND_RT_QNAME_LA):
            pass
        elif kind in (KIND_MULTINAME, KIND_MULTINAME_A):
            mn["name"] = r.u30()
            mn["ns_set"] = r.u30()
        elif kind in (KIND_MULTINAME_L, KIND_MULTINAME_LA):
            mn["ns_set"] = r.u30()
        elif kind == KIND_TYPENAME:
            mn["qname"] = r.u30()
            mn["params"] = [r.u30() for _ in range(r.u30())]
        else:
            raise AbcError(f"unknown multiname kind {kind:#x}")
        abc.multinames.append(mn)


def _parse_methods(r: Reader, abc: AbcFile) -> None:
    n = r.u30()
    abc.methods = []
    for _ in range(n):
        m = MethodInfo()
        m.param_count = r.u30()
        m.return_type = r.u30()
        m.param_types = [r.u30() for _ in range(m.param_count)]
        m.name = r.u30()
        m.flags = r.u8()
        if m.flags & 0x08:  # HAS_OPTIONAL
            cnt = r.u30()
            m.options = [(r.u30(), r.u8()) for _ in range(cnt)]
        if m.flags & 0x80:  # HAS_PARAM_NAMES
            m.param_names = [r.u30() for _ in range(m.param_count)]
        abc.methods.append(m)


def _parse_metadata(r: Reader, abc: AbcFile) -> None:
    # FFDec ABC.java：name_index, values_count, 然后 keys[values_count], 再 values[values_count]
    n = r.u30()
    abc.metadata = []
    for _ in range(n):
        name = r.u30()
        cnt = r.u30()
        keys = [r.u30() for _ in range(cnt)]
        values = [r.u30() for _ in range(cnt)]
        abc.metadata.append({"name": name, "items": list(zip(keys, values))})


def _parse_traits(r: Reader, abc: AbcFile) -> list[Trait]:
    n = r.u30()
    out: list[Trait] = []
    # AVM2（avmplus Traits.cpp SlotIdCalculator::calc_id）：slot/const/class trait 的 slot_id 为 0 时
    # 按出现顺序隐式分配 1,2,3...（显式 id 则提升计数器）。运行时 slot 数组按此 id 索引。
    slot_counter = 0
    for _ in range(n):
        t = Trait()
        t.name = r.u30()
        tag = r.u8()
        t.kind = tag & TRAIT_KIND_MASK
        t.attr = tag & 0xF0
        if t.kind in (TRAIT_SLOT, TRAIT_CONST):
            t.slot_id = r.u30()
            if t.slot_id == 0:
                slot_counter += 1
                t.slot_id = slot_counter
            elif slot_counter < t.slot_id:
                slot_counter = t.slot_id
            t.type_name = r.u30()
            t.vindex = r.u30()
            if t.vindex:
                t.vkind = r.u8()
        elif t.kind in (TRAIT_GETTER, TRAIT_SETTER, TRAIT_METHOD):
            t.slot_id = r.u30()  # disp id
            t.method_index = r.u30()
        elif t.kind == TRAIT_CLASS:
            t.slot_id = r.u30()
            if t.slot_id == 0:
                slot_counter += 1
                t.slot_id = slot_counter
            elif slot_counter < t.slot_id:
                slot_counter = t.slot_id
            t.class_index = r.u30()
        elif t.kind == TRAIT_FUNCTION:
            t.slot_id = r.u30()
            t.method_index = r.u30()
        else:
            raise AbcError(f"unknown trait kind {t.kind} (tag {tag:#x})")
        if t.attr & ATTR_METADATA:
            cnt = r.u30()
            t.metadata = [r.u30() for _ in range(cnt)]
        out.append(t)
    return out


def _parse_instances_classes(r: Reader, abc: AbcFile) -> None:
    # ABC 布局：class_count 之后先连续 vec(InstanceInfo)，再连续 vec(ClassInfo)（FFDec ABC.java 同序）
    n = r.u30()
    abc.instances = []
    abc.classes = []
    for _ in range(n):
        inst = InstanceInfo()
        inst.name = r.u30()
        inst.super_name = r.u30()
        inst.flags = r.u8()
        if inst.flags & 0x08:
            inst.protected_ns = r.u30()
        inst.interfaces = [r.u30() for _ in range(r.u30())]
        inst.init_method = r.u30()
        inst.traits = _parse_traits(r, abc)
        abc.instances.append(inst)
    for _ in range(n):
        cls = ClassInfo()
        cls.init_method = r.u30()
        cls.traits = _parse_traits(r, abc)
        abc.classes.append(cls)


def _parse_scripts(r: Reader, abc: AbcFile) -> None:
    n = r.u30()
    abc.scripts = []
    for _ in range(n):
        s = ScriptInfo()
        s.init_method = r.u30()
        s.traits = _parse_traits(r, abc)
        abc.scripts.append(s)


def _parse_method_bodies(r: Reader, abc: AbcFile) -> None:
    n = r.u30()
    abc.method_bodies = []
    for _ in range(n):
        b = MethodBody()
        b.method_index = r.u30()
        b.max_stack = r.u30()
        b.local_count = r.u30()
        b.init_scope_depth = r.u30()
        b.max_scope_depth = r.u30()
        b.code = r.bytes(r.u30())
        exc = r.u30()
        for _ in range(exc):
            b.exceptions.append({
                "from": r.u30(), "to": r.u30(), "target": r.u30(),
                "type": r.u30(), "var": r.u30(),
            })
        b.traits = _parse_traits(r, abc)
        abc.method_bodies.append(b)


def iter_swf_abc(data: bytes, *, symbols: dict[int, str] | None = None,
                 frames: dict[int, int] | None = None,
                 timeline: Callable[[int, memoryview], None] | None = None) -> list[tuple[str, bytes]]:
    """从 SWF 提取全部 DoABC 载荷，返回 [(name, abc_bytes), ...]。"""
    if len(data) < 8:
        raise AbcError("truncated SWF header")
    if data[:3] == b"CWS":
        # Some authored movies omit the zlib trailer while retaining the
        # entire SWF payload. Require the declared size in that case. A bad
        # checksum or deflate error still propagates from decompress().
        stream = zlib.decompressobj()
        body = stream.decompress(memoryview(data)[8:]) + stream.flush()
        if not stream.eof and len(body) + 8 != struct.unpack_from("<I", data, 4)[0]:
            raise AbcError("truncated CWS payload")
    elif data[:3] == b"FWS":
        body = data[8:]
    elif data[:3] == b"ZWS":
        # SWF ZWS 布局（实测 AIR/Flash 输出）：
        #   sig(3) + version(1) + uncompressed_len(u32) + compressed_len(u32)
        #   + 5 字节 LZMA props（1 字节 lc/lp/pb + 4 字节 dict_size LE）
        #   + 原始 LZMA1 流
        import lzma
        uncompressed_len = struct.unpack_from("<I", data, 4)[0]
        compressed_len = struct.unpack_from("<I", data, 8)[0]
        props = data[12:17]
        payload = data[17:17 + compressed_len] if compressed_len else data[17:]
        lc_lp_pb = props[0]
        pb = lc_lp_pb // 45
        rest = lc_lp_pb % 45
        lp = rest // 9
        lc = rest % 9
        dict_size = struct.unpack_from("<I", props, 1)[0]
        flt = {"id": lzma.FILTER_LZMA1, "dict_size": max(4096, dict_size),
               "lc": lc, "lp": lp, "pb": pb}
        body = lzma.decompress(payload, format=lzma.FORMAT_RAW, filters=[flt])
        if len(body) > uncompressed_len:
            body = body[:uncompressed_len]
    else:
        raise AbcError("not SWF/ABC data")
    if not body:
        raise AbcError("empty SWF payload")
    nb = body[0] >> 3
    pos = (5 + nb * 4 + 7) // 8 + 4
    if frames is not None:
        if pos > len(body):
            raise AbcError("truncated SWF frame header")
        frames[0] = struct.unpack_from("<H", body, pos - 2)[0]
    # Optional read-only views reuse the already decompressed SWF. Consumers
    # process each timeline in place without copying embedded bitmaps or audio.
    if timeline is not None:
        timeline(0, memoryview(body)[pos:])
    out: list[tuple[str, bytes]] = []
    while pos + 2 <= len(body):
        th = struct.unpack_from("<H", body, pos)[0]
        pos += 2
        code, ln = th >> 6, th & 63
        if ln == 63:
            ln = struct.unpack_from("<I", body, pos)[0]
            pos += 4
        if code == 39 and (frames is not None or timeline is not None):  # DefineSprite
            if ln < 4 or pos + ln > len(body):
                raise AbcError("truncated DefineSprite")
            sprite_id, count = struct.unpack_from("<HH", body, pos)
            if frames is not None:
                frames[sprite_id] = count
            if timeline is not None:
                timeline(sprite_id, memoryview(body)[pos+4:pos+ln])
        if code == 76 and symbols is not None:  # SymbolClass, zero denotes the document.
            stop = pos + ln
            if ln < 2 or stop > len(body):
                raise AbcError("truncated SymbolClass")
            count = struct.unpack_from("<H", body, pos)[0]
            at = pos + 2
            for _ in range(count):
                end = body.find(b"\x00", at + 2, stop)
                if end < 0:
                    raise AbcError("malformed SymbolClass name")
                symbol = struct.unpack_from("<H", body, at)[0]
                symbols[symbol] = decode_abc_string(body[at+2:end])
                at = end + 1
        if code in (72, 82):
            if pos + ln > len(body):
                raise AbcError("truncated DoABC payload")
            if code == 72:  # DoABCDefine, no flags or name
                out.append(("", body[pos:pos + ln]))
            else:
                end = body.find(b"\x00", pos + 4, pos + ln)
                if end < 0:
                    raise AbcError("missing DoABC name terminator")
                name = decode_abc_string(body[pos + 4:end])
                out.append((name, body[end + 1:pos + ln]))
        elif code == 0:
            break
        pos += ln
    return out


def describe(abc: AbcFile) -> str:
    return (f"ABC v{abc.major}.{abc.minor}: strings={len(abc.strings) - 1} "
            f"methods={len(abc.methods)} classes={len(abc.classes)} "
            f"scripts={len(abc.scripts)} bodies={len(abc.method_bodies)}")


if __name__ == "__main__":
    import sys
    path = sys.argv[1]
    raw = open(path, "rb").read()
    if raw[:3] in (b"CWS", b"FWS"):
        for name, abc_bytes in iter_swf_abc(raw):
            try:
                abc = parse_abc(abc_bytes)
                print(f"[{name}] {describe(abc)}")
            except Exception as e:  # noqa: BLE001
                print(f"[{name}] PARSE ERROR: {e}")
    else:
        abc = parse_abc(raw)
        print(describe(abc))
