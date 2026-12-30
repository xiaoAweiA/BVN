"""AS3 运行时（Python 实现，向 LLVM 生成的机器码暴露 C 符号）。

不依赖 DLL：所有 bvnrt_* 符号通过 ctypes.CFUNCTYPE 回调实现，
地址由 llvm.add_symbol 注册给 MCJIT。这样 LLVM 编译出的原生代码可以直接
调用这些回调（符号名与 C 运行时一致，未来可替换为签名后的 C++ DLL/宿主内建）。

值编码（64-bit tagged，与 llvm_codegen.py 一致）：
    tag 0 = double（IEEE754 原始位）
    tag 1 = int32   tag 2 = uint32   tag 3 = bool
    tag 4 = null    tag 5 = undefined
    tag 6 = string  tag 7 = object   tag 8 = function  tag 9 = array  tag 10 = class
"""

from __future__ import annotations

import ctypes
import math
import operator
from typing import Any, Callable

T_DOUBLE, T_INT, T_UINT, T_BOOL = 0, 1, 2, 3
T_NULL, T_UNDEF, T_STRING, T_OBJECT = 4, 5, 6, 7
T_FUNCTION, T_ARRAY, T_CLASS = 8, 9, 10

MASK = 0xFFFFFFFFFFFFFFFF
BOX = 0x7FF9000000000000
WITH_BOX = 0x7FFA000000000000


def scope_value(value):
    return value ^ (BOX ^ WITH_BOX) if (value >> 48) == (WITH_BOX >> 48) else value


PAYLOAD_MASK = (1 << 44) - 1


def pack(tag: int, payload: int) -> int:
    return BOX | ((payload & PAYLOAD_MASK) << 4) | tag


def tag_of(v: int) -> int:
    return (v & 0xF) if v >> 48 == BOX >> 48 else T_DOUBLE


def payload(v: int) -> int:
    return (v >> 4) & PAYLOAD_MASK


def from_double(d: float) -> int:
    bits = ctypes.c_uint64.from_buffer(ctypes.c_double(d)).value
    if math.isnan(d):
        # Keep the sign observable by ByteArray.writeDouble while reserving
        # the tagged-atom range. Match as3rt_double in as3_value.hpp.
        return (bits & (1 << 63)) | 0x7FF8000000000000
    return bits


def to_double_bits(v: int) -> float:
    return ctypes.c_double.from_buffer(ctypes.c_uint64(v & MASK)).value


class As3Runtime:
    def __init__(self):
        self.strings: list[str] = []
        self.objects: list[dict[str, int]] = []       # handle -> props
        self.obj_class: list[str] = []
        self.methods: list[dict[str, int]] = []        # handle -> {name: fn_atom}
        self.arrays: list[list[int]] = []
        self.functions: list[Callable[[int, int, list[int]], int]] = []
        self.global_props: dict[str, int] = {}
        self.global_handle = 0
        self.prop_hooks: dict[tuple[int, str], object] = {}
        self.classes: dict[str, int] = {}
        self.cfuncs: list[Any] = []                    # keep CFUNCTYPE objects alive
        self._syms: dict[str, int] = {}
        self._bind_all()
        self._init_builtin_classes()

    def _init_builtin_classes(self):
        """注册内建类对象（Object/String/Number/int/uint/Boolean/Array/Function/Class/Error 等），
        供 getlex 在全局作用域解析（真实 AVM2 中这些是全局内建 traits）。"""
        for name in ("Object", "Class", "Global", "String", "Number", "int", "uint", "Boolean",
                     "Array", "Function", "Error", "TypeError", "RangeError", "ReferenceError",
                     "SyntaxError", "URIError", "EvalError", "DefinitionError", "ArgumentError", "VerifyError", "SecurityError",
                     "IOError", "EOFError", "MemoryError",
                     "Vector", "RegExp", "Date", "Math", "JSON", "XML", "XMLList", "Namespace",
                     "QName", "Dictionary", "ByteArray", "BitmapData", "Bitmap", "DisplayObject",
                     "DisplayObjectContainer", "InteractiveObject", "Sprite", "MovieClip", "Shape", "MorphShape", "TextField", "StaticText",
                     "SimpleButton", "Stage", "Loader", "LoaderInfo", "LoaderContext",
                     "ApplicationDomain", "SecurityDomain", "IEventDispatcher", "EventDispatcher", "Event",
                     "MouseEvent", "KeyboardEvent", "Timer", "TimerEvent", "Sound",
                     "SoundChannel", "Graphics", "Matrix", "Point", "Rectangle", "ColorTransform",
                     "Timer", "URLRequest", "URLLoader", "EmbeddedMovieClip", "void", "*"):
            cls_obj = self.new_object(name)
            atom = pack(T_CLASS, payload(cls_obj))
            self.classes[name] = atom
            if name.endswith("Error"):
                base = {"Error": "Object", "EOFError": "IOError"}.get(name, "Error")
                self.class_meta[name] = {"super": base, "interfaces": [], "slots": {}}

    # ---- 值辅助 -----------------------------------------------------------
    def make_string(self, s: str) -> int:
        self.strings.append(s)
        return pack(T_STRING, len(self.strings) - 1)

    def str_value(self, v: int) -> str:
        if tag_of(v) == T_STRING:
            return self.strings[payload(v)]
        return self.to_string(v)

    def new_object(self, cls: str = "Object") -> int:
        self.objects.append({})
        self.obj_class.append(cls)
        self.methods.append({})
        return pack(T_OBJECT, len(self.objects) - 1)

    def new_array(self, n: int = 0) -> int:
        self.arrays.append([pack(T_UNDEF, 0)] * max(0, n))
        return pack(T_ARRAY, len(self.arrays) - 1)

    def as_number(self, v: int) -> float:
        t = tag_of(v)
        if t == T_DOUBLE:
            return to_double_bits(v)
        if t == T_INT:
            return float(self._signed32(v))
        if t == T_UINT:
            return float(payload(v))
        if t == T_BOOL:
            return 1.0 if payload(v) else 0.0
        if t == T_NULL:
            return 0.0
        if t == T_STRING:
            text = self.str_value(v).strip(" \t\r\n\v\f")
            if not text:
                return 0.0
            try:
                return float(int(text, 16)) if text.lower().startswith("0x") else float(text)
            except (ValueError, OverflowError):
                return float("nan")
        return float("nan")

    def as_int(self, v: int) -> int:
        t = tag_of(v)
        if t == T_INT:
            return self._signed32(v)
        if t == T_UINT:
            return payload(v) & 0xFFFFFFFF
        if t == T_BOOL:
            return 1 if payload(v) else 0
        d = self.as_number(v)
        if isinstance(d, float) and not math.isfinite(d):
            return 0
        return int(d) & 0xFFFFFFFF if not isinstance(d, int) else d

    def as_bool(self, v: int) -> int:
        t = tag_of(v)
        if t == T_BOOL:
            return 1 if payload(v) else 0
        if t in (T_NULL, T_UNDEF):
            return 0
        if t == T_DOUBLE:
            d = to_double_bits(v)
            return 1 if (not math.isnan(d) and d != 0.0) else 0
        if t == T_INT:
            return 1 if self._signed32(v) != 0 else 0
        if t == T_UINT:
            return 1 if payload(v) else 0
        if t == T_STRING:
            return 1 if self.strings[payload(v)] else 0
        return 1

    def _xml_kind(self, atom):
        if tag_of(atom) == T_OBJECT and self.obj_class[payload(atom)] in ("XML", "XMLList"):
            return self.obj_class[payload(atom)]
        return None

    def _xml_items(self, atom):
        kind = self._xml_kind(atom)
        if not kind:
            return []
        if kind == "XML":
            return [atom]
        fields = self.objects[payload(atom)]
        return [fields[str(i)] for i in range(len(fields)) if str(i) in fields]

    def to_string(self, v: int) -> str:
        t = tag_of(v)
        if t == T_STRING:
            idx = payload(v)
            if idx < len(self.strings):
                return self.strings[idx]
            return ""
        if t == T_BOOL:
            return "true" if payload(v) else "false"
        if t == T_NULL:
            return "null"
        if t == T_UNDEF:
            return "undefined"
        if t == T_OBJECT and self._xml_kind(v):
            nodes = [self.objects[payload(n)] for n in self._xml_items(v) if self._xml_kind(n) == "XML"]
            complex_content = (any(self.as_bool(n.get("__complex", pack(T_BOOL, 0))) for n in nodes)
                               or len(nodes) > 1 and any("tag" in n and self.as_bool(n["tag"]) and
                                                        "__attribute" not in n for n in nodes))
            key = "__markup" if complex_content else "text"
            return ("\n" if complex_content else "").join(
                self.str_value(n[key]) for n in nodes if key in n and tag_of(n[key]) == T_STRING)
        if t == T_OBJECT and self.obj_class[payload(v)] == "Namespace":
            uri = self.objects[payload(v)].get("uri", pack(T_UNDEF, 0))
            return self.to_string(uri) if tag_of(uri) == T_STRING else ""
        d = self.as_number(v)
        if math.isnan(d):
            return "NaN"
        if math.isinf(d):
            return "Infinity" if d > 0 else "-Infinity"
        if isinstance(d, float) and d.is_integer():
            return str(int(d))
        return repr(d)

    # ---- 符号实现 ---------------------------------------------------------
    def _bind_all(self):
        u64 = ctypes.c_uint64
        i32 = ctypes.c_int32
        i64 = ctypes.c_int64
        dbl = ctypes.c_double
        vp = ctypes.c_void_p
        ap64 = ctypes.POINTER(ctypes.c_uint64)

        def cb(name, restype, argtypes, impl):
            ft = ctypes.CFUNCTYPE(restype, *argtypes)
            fn = ft(impl)
            self.cfuncs.append(fn)
            self._syms[name] = ctypes.cast(fn, ctypes.c_void_p).value or 0

        def cstr(ptr) -> str:
            if not ptr:
                return ""
            return ctypes.cast(ptr, ctypes.c_char_p).value.decode("utf-8", "replace")

        # 常量
        cb("bvnrt_push_int", u64, [i32], lambda v: pack(T_INT, v & 0xFFFFFFFF))
        cb("bvnrt_push_uint", u64, [u64], lambda v: pack(T_UINT, v & 0xFFFFFFFF))
        cb("bvnrt_push_double", u64, [dbl], lambda d: from_double(d))
        cb("bvnrt_push_string", u64, [ctypes.c_char_p], lambda p: self.make_string(cstr(p)))
        cb("bvnrt_push_string_bytes", u64, [ctypes.c_void_p, i32],
           lambda p, n: self.make_string(ctypes.string_at(p, n).decode("utf-8", "replace")))
        cb("bvnrt_push_true", u64, [], lambda: pack(T_BOOL, 1))
        cb("bvnrt_push_false", u64, [], lambda: pack(T_BOOL, 0))
        cb("bvnrt_push_null", u64, [], lambda: pack(T_NULL, 0))
        cb("bvnrt_push_undefined", u64, [], lambda: pack(T_UNDEF, 0))
        cb("bvnrt_push_nan", u64, [], lambda: from_double(float("nan")))

        cb("bvnrt_to_bool", i32, [u64], lambda v: self.as_bool(v))
        cb("bvnrt_to_int", i32, [u64], lambda v: self.as_int(v))
        cb("bvnrt_to_number", dbl, [u64], lambda v: self.as_number(v))

        cb("bvnrt_convert_bool", u64, [u64], lambda v: pack(T_BOOL, self.as_bool(v)))
        cb("bvnrt_convert_int", u64, [u64], lambda v: pack(T_INT, self.as_int(v) & 0xFFFFFFFF))
        cb("bvnrt_convert_double", u64, [u64], lambda v: from_double(self.as_number(v)))
        cb("bvnrt_convert_string", u64, [u64], lambda v: self.make_string(self.to_string(v)))

        # 对象/数组
        cb("bvnrt_new_object", u64, [ctypes.c_char_p], lambda p: self.new_object(cstr(p) or "Object"))
        cb("bvnrt_new_array", u64, [i32], lambda n: self.new_array(n))
        def array_set(a, i, v):
            if tag_of(a) == T_ARRAY and i >= 0:
                items = self.arrays[payload(a)]
                while len(items) <= i:
                    items.append(pack(T_UNDEF, 0))
                items[i] = v
        cb("bvnrt_array_set", None, [u64, i32, u64], array_set)
        def array_get(a, i):
            if tag_of(a) == T_ARRAY and 0 <= i < len(self.arrays[payload(a)]):
                return self.arrays[payload(a)][i]
            return pack(T_UNDEF, 0)
        cb("bvnrt_array_get", u64, [u64, i32], array_get)

        cb("bvnrt_get_global", u64, [], lambda: self._get_global())
        cb("bvnrt_get_global_property", u64, [ctypes.c_char_p],
           lambda p: self.global_props.get(cstr(p), pack(T_UNDEF, 0)))
        cb("bvnrt_register_class", None, [ctypes.c_char_p, u64],
           lambda p, k: self.classes.__setitem__(cstr(p), k))
        cb("bvnrt_register_class_indexed", None, [i32, i32, u64],
           lambda a, c, k: self.classes.__setitem__(f"{a}:{c}", k))
        cb("bvnrt_get_class", u64, [i32, i32],
           lambda a, c: self.classes.get(f"{a}:{c}", pack(T_UNDEF, 0)))

        def set_prop(obj, name, val):
            if tag_of(obj) in (T_OBJECT, T_CLASS):
                n = cstr(name)
                h = payload(obj)
                hook = self.prop_hooks.get((h, n))
                if hook is not None:
                    hook(val)
                sn = self.slot_names.get(h)
                if sn and n in sn and n not in self.objects[h]:
                    sid = sn[n]
                    set_slot(obj, sid, val)
                    return
                self.objects[h][n] = val
        cb("bvnrt_set_property", None, [u64, ctypes.c_char_p, u64], set_prop)
        cb("bvnrt_assign_property", None, [u64, ctypes.c_char_p, u64], set_prop)
        def set_prop_dyn(obj, name_atom, val):
            if tag_of(obj) == T_OBJECT and tag_of(name_atom) == T_STRING:
                set_prop(obj, self.str_value(name_atom).encode("utf8"), val)
        cb("bvnrt_set_property_dyn", None, [u64, u64, u64], set_prop_dyn)
        cb("bvnrt_assign_property_dyn", None, [u64, u64, u64], set_prop_dyn)
        cb("bvnrt_get_scoped", u64, [u64, u64, ctypes.c_char_p],
           lambda obj, key, ns: get_prop_dyn(obj, key))
        cb("bvnrt_set_scoped", None, [u64, u64, u64, ctypes.c_char_p, ctypes.c_int32],
           lambda obj, key, value, ns, init: set_prop_dyn(obj, key, value))
        def get_prop(obj, name):
            if tag_of(obj) in (T_OBJECT, T_CLASS):
                h = payload(obj)
                n = cstr(name)
                if n in self.objects[h]:
                    return self.objects[h][n]
                if n in self.methods[h]:
                    # AS3 绑定方法：取方法引用会绑定接收者（receiver），
                    # 这样 `defineAction = $fighter_ctrler.defineAction` 之后再调用时 this 仍为 $fighter_ctrler。
                    return self._bind_method(obj, self.methods[h][n])
                # 继承/原型链查找
                v = self._lookup_prop_chain(obj, n)
                if v is not None:
                    return v
            return pack(T_UNDEF, 0)
        def read_prop(obj, name):
            if name and name.startswith(b"@"):
                key = cstr(name)[1:] or "*"
                return get_descendants(obj, self.make_string(key), pack(T_UNDEF, 0), 11 if key == "*" else 9)
            return get_prop(obj, name)
        cb("bvnrt_get_property", u64, [u64, ctypes.c_char_p], read_prop)
        # ---- 新增 AVM2 语义（真实 slot 数组 / 类域 / 类型判定 / 闭包 / 异常）----
        self.slot_arrays = {}
        self.activation_types = {}
        self.class_meta = {}
        self.thrown = [None]
        def set_slot(obj, idx, val):
            if tag_of(obj) != T_OBJECT: return
            h = payload(obj)
            kind = self.activation_types.get(h, {}).get(idx)
            if kind:
                if kind in ("int", "uint"):
                    val = pack(T_INT if kind == "int" else T_UINT, self.as_int(val) & 0xFFFFFFFF)
                elif kind == "Number":
                    val = from_double(self.as_number(val))
                elif kind == "Boolean":
                    val = pack(T_BOOL, self.as_bool(val))
                elif tag_of(val) in (T_UNDEF, T_NULL):
                    val = pack(T_NULL, 0)
                elif kind == "String":
                    val = self.make_string(self.to_string(val))
                elif kind != "Object":
                    val = type_operation(val, kind.encode("utf8"), 0)
                if self.thrown[0] is not None:
                    return
            sl = self.slot_arrays.setdefault(h, [])
            if idx < 0: idx = 0
            while len(sl) <= idx: sl.append(pack(T_UNDEF, 0))
            sl[idx] = val
        def get_slot(obj, idx):
            if tag_of(obj) != T_OBJECT: return pack(T_UNDEF, 0)
            sl = self.slot_arrays.get(payload(obj))
            if sl is not None and 0 <= idx < len(sl): return sl[idx]
            return pack(T_UNDEF, 0)
        self.slot_names = {}

        def typed_activation(layout):
            obj = self.new_object("Activation")
            h = payload(obj)
            fields = self.activation_types[h] = {}
            names = self.slot_names[h] = {}
            defaults = {"Number": from_double(float("nan")), "uint": pack(T_UINT, 0),
                        "int": pack(T_INT, 0), "Boolean": pack(T_BOOL, 0)}
            try:
                while layout:
                    i, n, size, layout = layout.split(b":", 3)
                    i, n, size = int(i), int(n), int(size)
                    if i < 1 or i > 65535 or n < 0 or size < 0 or n+size > len(layout):
                        return type_failure(1107)
                    names[layout[:n].decode("utf8")] = i
                    kind = layout[n:n+size].decode("utf8")
                    layout = layout[n+size:]
                    if kind and kind != "*":
                        fields[i] = kind
                        set_slot(obj, i, defaults.get(kind, pack(T_NULL, 0)))
            except ValueError:
                return type_failure(1107)
            return obj
        cb("bvnrt_new_typed_activation", u64, [ctypes.c_char_p], typed_activation)
        def bind_slot_name(obj, name, slot_id):
            if tag_of(obj) in (T_OBJECT, T_CLASS):
                self.slot_names.setdefault(payload(obj), {})[cstr(name)] = slot_id
        cb("bvnrt_bind_slot_name", None, [u64, ctypes.c_char_p, i32], bind_slot_name)
        cb("bvnrt_set_slot", None, [u64, i32, u64], set_slot)
        cb("bvnrt_get_slot", u64, [u64, i32], get_slot)
        def new_closure(fn_name, scope_count, scope_arr):
            name = cstr(fn_name)
            scope = []
            if scope_arr and scope_count:
                arr = ctypes.cast(scope_arr, ctypes.POINTER(ctypes.c_uint64))
                scope = [int(arr[i]) for i in range(scope_count)]
            env = self.new_object("ClosureEnv")
            for i, sv in enumerate(scope):
                self.objects[payload(env)][str(i)] = sv
            native_fn = getattr(self, "_closure_natives", {}).get(name)
            body_fn = getattr(self, "_closure_bodies", {}).get(name)
            def invoke(self_atom, argc, args):
                if native_fn is not None:
                    return native_fn(self_atom, argc, args, env)
                if body_fn is None:
                    return pack(T_UNDEF, 0)
                return body_fn(self_atom, argc, args, scope)
            fa = self._add_function(invoke, name)
            self.funcs_scope = getattr(self, "funcs_scope", {})
            self.funcs_scope[payload(fa)] = env
            return fa
        cb("bvnrt_new_closure", u64, [ctypes.c_char_p, i32, ctypes.c_void_p], new_closure)
        def closure_parent_scope(e, i):
            if tag_of(e) in (T_OBJECT, T_NULL):
                # e 可能是对象句柄或 ClosureEnv atom；统一解包对象索引
                h = payload(e)
                if 0 <= h < len(self.objects):
                    return self.objects[h].get(str(i), pack(T_UNDEF, 0))
            return pack(T_UNDEF, 0)
        cb("bvnrt_closure_parent_scope", u64, [u64, i32], closure_parent_scope)
        # AVM2 NEED_REST：argv[paramCount..argc) 组成真实 Array（与 C++ runtime bvnrt_rest_array 等价）
        def rest_array(argc, argv, param_count):
            out = self.new_array(0)
            if argv:
                for i in range(param_count, argc):
                    self.arrays[payload(out)].append(argv[i])
            return out
        cb("bvnrt_rest_array", u64, [i32, ctypes.POINTER(u64), i32], rest_array)
        cb("bvnrt_is_not_undefined", i32, [u64], lambda v: 0 if tag_of(v) == T_UNDEF else 1)
        def _tail(s):
            return s.replace(":", ".").split(".")[-1]
        def type_failure(code):
            if self.thrown[0] is None:
                self.throw_type_error(f"Error #{code}")
                fields = self.objects[payload(self.thrown[0])]
                fields["name"] = self.make_string("TypeError")
                fields["errorID"] = pack(T_INT, code)
            return pack(T_UNDEF, 0)

        def is_type(val, typev):
            if tag_of(typev) != T_CLASS:
                t = tag_of(typev)
                type_failure(1010 if t == T_UNDEF else 1041 if t in (T_FUNCTION, T_OBJECT, T_ARRAY) else 1009)
                return False
            tname = self.obj_class[payload(typev)]
            tt = _tail(tname)
            if tt in ("void", "*"): return True
            vt = tag_of(val)
            if vt in (T_NULL, T_UNDEF): return False
            if tname == "Object": return True
            if vt == T_STRING: return tt == "String"
            if vt == T_BOOL: return tt == "Boolean"
            if vt == T_DOUBLE:
                d = to_double_bits(val)
                if tt == "Number": return True
                if tt == "int": return d.is_integer() and -2147483648 <= d <= 2147483647
                if tt == "uint": return d.is_integer() and 0 <= d <= 4294967295
                return False
            if vt == T_INT:
                iv = self._signed32(val)
                if tt in ("Number", "int"): return True
                if tt == "uint": return iv >= 0
                return False
            if vt == T_UINT:
                uv = payload(val) & 0xFFFFFFFF
                if tt in ("Number", "uint"): return True
                if tt == "int": return uv <= 0x7FFFFFFF
                return False
            if tt == "Object": return vt in (T_OBJECT, T_ARRAY, T_FUNCTION, T_CLASS)
            if tt == "Array": return vt == T_ARRAY
            if tt == "Function": return vt == T_FUNCTION
            if tt == "Class": return vt == T_CLASS
            if vt not in (T_OBJECT, T_CLASS): return False
            vc = self.obj_class[payload(val)]
            if vc == tname or _tail(vc) == tt: return True
            cur = vc
            for _ in range(32):
                meta = self.class_meta.get(cur)
                if not meta: break
                if _tail(cur) == tt: return True
                if any(_tail(i) == tt for i in meta.get("interfaces", [])): return True
                cur = meta.get("super", "")
                if not cur: break
            return False
        def op_astype(val, typev):
            return val if is_type(val, typev) else pack(T_NULL, 0)
        def op_istype(val, typev):
            return pack(T_BOOL, 1 if is_type(val, typev) else 0)
        cb("bvnrt_op_astype", u64, [u64, u64], op_astype)
        cb("bvnrt_op_istype", u64, [u64, u64], op_istype)
        def convert_object(v):
            if tag_of(v) == T_NULL:
                return type_failure(1009)
            if tag_of(v) == T_UNDEF:
                return type_failure(1010)
            return v

        def type_operation(v, name, mode):
            if tag_of(v) in (T_NULL, T_UNDEF):
                return pack(T_BOOL if mode == 1 else T_NULL, 0)
            key = cstr(name)
            cls = self.classes.get(key, self.classes.get(_tail(key)))
            if cls is None:
                return type_failure(1014)
            if mode == 1:
                return op_istype(v, cls)
            if is_type(v, cls):
                return v
            return pack(T_NULL, 0) if mode == 2 else type_failure(1034)

        def instance_of(v, ctor):
            if tag_of(ctor) not in (T_CLASS, T_FUNCTION):
                return type_failure(1040)
            if tag_of(v) == T_UNDEF:
                return type_failure(1010)
            if tag_of(v) == T_NULL or tag_of(ctor) == T_FUNCTION:
                return pack(T_BOOL, 0)
            name = self.obj_class[payload(ctor)]
            if name in ("int", "uint"):
                return pack(T_BOOL, 0)
            if tag_of(v) == T_OBJECT:
                current = self.obj_class[payload(v)]
                for _ in range(64):
                    if name == current or name == "Object":
                        return pack(T_BOOL, 1)
                    current = self.class_meta.get(current, {}).get("super", "")
                    if not current:
                        break
                return pack(T_BOOL, 0)
            return op_istype(v, ctor)

        cb("bvnrt_convert_object", u64, [u64], convert_object)
        cb("bvnrt_type_operation", u64, [u64, ctypes.c_char_p, i32], type_operation)
        cb("bvnrt_instanceof", u64, [u64, u64], instance_of)
        def check_filter(value):
            tag = tag_of(value)
            if tag == T_OBJECT and self.obj_class[payload(value)] in ("XML", "XMLList"):
                return value
            if self.thrown[0] is None:
                code = {T_NULL: 1009, T_UNDEF: 1010}.get(tag, 1123)
                self.throw_type_error(f"Error #{code}")
                fields = self.objects[payload(self.thrown[0])]
                fields["name"] = self.make_string("TypeError")
                fields["errorID"] = pack(T_INT, code)
            return pack(T_UNDEF, 0)
        cb("bvnrt_check_filter", u64, [u64], check_filter)
        def construct_call(fn_atom, argc, argv):
            args = [argv[i] for i in range(argc)] if argv else []
            if tag_of(fn_atom) == T_FUNCTION:
                obj = self.new_object("Object")
                self.functions[payload(fn_atom)](obj, argc, args)
                return obj
            if tag_of(fn_atom) in (T_CLASS, T_OBJECT):
                cls = fn_atom
                if hasattr(self, "class_ctor") and cls in self.class_ctor:
                    return self.instantiate(cls, args)
                if tag_of(cls) == T_CLASS:
                    return self.new_object(self.obj_class[payload(cls)] if payload(cls) < len(self.obj_class) else "Object")
            return self.new_object("Object")
        cb("bvnrt_construct_call", u64, [u64, i32, ap64], construct_call)
        def applytype(f, n, argv):
            if n > 0 and tag_of(f) == T_FUNCTION:
                self.vector_types = getattr(self, "vector_types", {})
                et = self.obj_class[payload(argv[0])] if tag_of(argv[0]) in (T_CLASS, T_OBJECT) else ""
                self.vector_types[payload(f)] = et
            return f
        cb("bvnrt_applytype", u64, [u64, i32, ap64], applytype)
        def define_class(qname, super_name, n_ifaces, ifaces):
            names = [cstr(ifaces[i]) if ifaces else "" for i in range(n_ifaces)] if ifaces else []
            self.class_meta[qname] = {"super": super_name or "", "interfaces": names, "slots": {}}
            cls_obj = self.new_object(qname)
            atom = pack(T_CLASS, payload(cls_obj))
            self.classes[qname] = atom
            self.classes[qname.split(":")[-1]] = atom
            return atom
        cb("bvnrt_define_class", u64, [ctypes.c_char_p, ctypes.c_char_p, i32, ctypes.c_void_p], define_class)
        def class_add_method(cls_atom, name, fn_atom):
            if tag_of(cls_atom) == T_CLASS:
                self.methods[payload(cls_atom)][name] = fn_atom
        cb("bvnrt_class_add_method", None, [u64, ctypes.c_char_p, u64], class_add_method)
        def class_set_ctor(cls_atom, fn_atom):
            if tag_of(cls_atom) == T_CLASS:
                if not hasattr(self, "class_ctor"): self.class_ctor = {}
                self.class_ctor[cls_atom] = (lambda obj, argc, args, f=fn_atom: self.functions[payload(f)](obj, argc, args))
                self.objects[payload(cls_atom)]["ctor"] = fn_atom
        cb("bvnrt_class_set_ctor", None, [u64, u64], class_set_ctor)
        def class_add_slot(cls_atom, name, slot_id):
            if tag_of(cls_atom) == T_CLASS:
                qn = self.obj_class[payload(cls_atom)]
                self.class_meta.setdefault(qn, {"super": "", "interfaces": [], "slots": {}})["slots"][name] = slot_id
        cb("bvnrt_class_add_slot", None, [u64, ctypes.c_char_p, i32], class_add_slot)
        def class_scope(ptr):
            name = cstr(ptr)
            return self.classes.get(name, self.classes.get(name.replace(":", ".").split(".")[-1], pack(T_UNDEF, 0)))

        cb("bvnrt_class_scope", u64, [ctypes.c_char_p], class_scope)
        cb("bvnrt_class_get", u64, [ctypes.c_char_p], lambda q: self.classes.get(cstr(q), pack(T_UNDEF, 0)))
        def _super_class(decl_cls):
            if not decl_cls:
                return ""
            meta = self.class_meta.get(decl_cls)
            if meta:
                return meta.get("super", "")
            # 短名匹配
            for k, v in self.class_meta.items():
                if k == decl_cls or k.split(":")[-1].split(".")[-1] == decl_cls:
                    return v.get("super", "")
            return ""

        def _find_class_method(cls, name):
            seen = 0
            cur = cls
            while cur and seen < 32:
                seen += 1
                catom = self.classes.get(cur) or self.classes.get(cur.split(":")[-1].split(".")[-1])
                if catom is not None:
                    if name in self.methods[payload(catom)]:
                        return self.methods[payload(catom)][name]
                meta = self.class_meta.get(cur)
                if not meta:
                    break
                cur = meta.get("super", "")
            return None

        def call_super(obj, decl_cls, name, argc, argv):
            decl = cstr(decl_cls)
            nm = cstr(name)
            args = [argv[i] for i in range(argc)] if argv else []
            if tag_of(obj) not in (T_OBJECT, T_CLASS):
                return pack(T_UNDEF, 0)
            sup = _super_class(decl)
            fa = _find_class_method(sup, nm) if sup else None
            if fa is not None:
                return self.functions[payload(fa)](obj, argc, args)
            fn = self.methods[payload(obj)].get(nm)
            if fn is not None:
                return self.functions[payload(fn)](obj, argc, args)
            return pack(T_UNDEF, 0)
        cb("bvnrt_call_super", u64, [u64, ctypes.c_char_p, ctypes.c_char_p, i32, ap64], call_super)

        def get_super(obj, decl_cls, name):
            decl = cstr(decl_cls); nm = cstr(name)
            sup = _super_class(decl)
            if sup:
                fa = _find_class_method(sup, nm)
                if fa is not None:
                    return self._bind_method(obj, fa)
            return get_prop(obj, name)
        cb("bvnrt_get_super", u64, [u64, ctypes.c_char_p, ctypes.c_char_p], get_super)
        cb("bvnrt_set_super", None, [u64, ctypes.c_char_p, ctypes.c_char_p, u64],
           lambda o, dc, n, v: set_prop(o, n, v))

        def construct_super(this_obj, decl_cls, argc, argv):
            decl = cstr(decl_cls)
            args = [argv[i] for i in range(argc)] if argv else []
            sup = _super_class(decl)
            if sup and tag_of(this_obj) in (T_OBJECT, T_CLASS):
                # 复制父类实例方法到对象（若尚未有）
                h = payload(this_obj)
                catom = self.classes.get(sup) or self.classes.get(sup.split(":")[-1].split(".")[-1])
                if catom is not None:
                    for mn, fa in self.methods[payload(catom)].items():
                        # 仅复制父类实例方法；静态方法不覆盖实例
                        self.methods[h].setdefault(mn, fa)
                # 调用父类构造器
                ctor = None
                seen = 0; cur = sup
                while cur and seen < 32:
                    seen += 1
                    catom2 = self.classes.get(cur) or self.classes.get(cur.split(":")[-1].split(".")[-1])
                    if catom2 is not None:
                        c2 = getattr(self, "class_ctor", {}).get(catom2)
                        if c2 is not None:
                            ctor = c2; break
                    meta = self.class_meta.get(cur)
                    if not meta: break
                    cur = meta.get("super", "")
                if ctor is not None:
                    ctor(this_obj, argc, args)
            return pack(T_UNDEF, 0)
        cb("bvnrt_construct_super", u64, [u64, ctypes.c_char_p, i32, ap64], construct_super)
        cb("bvnrt_throw", u64, [u64], lambda v: (self.thrown.__setitem__(0, v), v)[1])
        cb("bvnrt_exception_take", u64, [], lambda: (lambda v: (self.thrown.__setitem__(0, None), v)[1])(self.thrown[0] or 0))
        cb("bvnrt_exception_pending", i32, [], lambda: 1 if self.thrown[0] is not None else 0)
        def del_prop(obj, name):
            if tag_of(obj) == T_OBJECT:
                self.objects[payload(obj)].pop(name, None)
            return pack(T_BOOL, 1)
        cb("bvnrt_del_property", u64, [u64, ctypes.c_char_p], lambda o, n: del_prop(o, cstr(n)))
        cb("bvnrt_del_property_dyn", u64, [u64, u64],
           lambda o, k: del_prop(o, self.str_value(k)) if tag_of(k) == T_STRING else pack(T_BOOL, 0))
        cb("bvnrt_typeof", u64, [u64], lambda v: self.make_string("xml" if self._xml_kind(v) else {
            T_BOOL: "boolean", T_INT: "number", T_UINT: "number", T_DOUBLE: "number",
            T_STRING: "string", T_FUNCTION: "function", T_OBJECT: "object", T_ARRAY: "object",
            T_NULL: "object", T_UNDEF: "undefined", T_CLASS: "object"}.get(tag_of(v), "object")))
        def op_in(key, obj):
            if tag_of(obj) == T_OBJECT:
                return pack(T_BOOL, 1 if self.str_value(key) in self.objects[payload(obj)] else 0)
            if tag_of(obj) == T_ARRAY:
                return pack(T_BOOL, 0)
            return pack(T_BOOL, 0)
        cb("bvnrt_op_in", u64, [u64, u64], op_in)
        cb("bvnrt_op_in_integer", u64, [u64, u64], op_in)

        # 迭代器协议（for each / for in）：AVM2 hasnext2 用 obj 上的内部游标。
        self._iter_state = {"obj": 0, "keys": [], "idx": 0}
        def _iter_keys(obj):
            keys = []
            if tag_of(obj) == T_OBJECT:
                h = payload(obj)
                if tag_of(obj) == T_ARRAY:
                    keys = list(range(len(self.arrays[h])))
                else:
                    keys = list(self.objects[h].keys())
            return keys
        def hasnext2(obj, idx_atom):
            try:
                i = int(self.as_number(idx_atom))
            except Exception:
                i = 0
            keys = _iter_keys(obj)
            if i < len(keys):
                self._iter_state = {"obj": obj, "keys": keys, "idx": i + 1}
                return pack(T_BOOL, 1)
            self._iter_state = {"obj": obj, "keys": keys, "idx": i}
            return pack(T_BOOL, 0)
        def hasnext2_index():
            return pack(T_INT, self._iter_state.get("idx", 0))
        def nextvalue(obj, idx_atom):
            try:
                i = int(self.as_number(idx_atom))
            except Exception:
                i = 0
            keys = _iter_keys(obj)
            # avmplus nextvalue: index 为 hasnext2 返回的 1-based 索引
            if i >= 1 and i - 1 < len(keys):
                k = keys[i - 1]
                if tag_of(obj) == T_ARRAY:
                    return self.arrays[payload(obj)][k]
                return self.objects[payload(obj)][k]
            return pack(T_UNDEF, 0)
        def nextname(obj, idx_atom):
            try:
                i = int(self.as_number(idx_atom))
            except Exception:
                i = 0
            keys = _iter_keys(obj)
            if i >= 1 and i - 1 < len(keys):
                k = keys[i - 1]
                return self.make_string(str(k))
            return pack(T_UNDEF, 0)
        cb("bvnrt_hasnext2", u64, [u64, u64], hasnext2)
        cb("bvnrt_hasnext", u64, [u64, u64], lambda obj, idx: pack(T_BOOL, 1 if int(self.as_number(idx)) < len(_iter_keys(obj)) else 0))
        cb("bvnrt_hasnext2_index", u64, [], hasnext2_index)
        cb("bvnrt_nextvalue", u64, [u64, u64], nextvalue)
        cb("bvnrt_nextname", u64, [u64, u64], nextname)


        def get_prop_dyn(obj, key):
            if tag_of(obj) == T_OBJECT and tag_of(key) == T_STRING:
                h = payload(obj)
                n = self.strings[payload(key)]
                if n in self.objects[h]:
                    return self.objects[h][n]
                if n in self.methods[h]:
                    return self.methods[h][n]
            return pack(T_UNDEF, 0)
        cb("bvnrt_get_property_dyn", u64, [u64, u64], get_prop_dyn)

        # 函数
        def make_function(name, cfunc_ptr, ident):
            return self._register_cfunc(cstr(name), cfunc_ptr, ident)
        cb("bvnrt_make_function", u64, [ctypes.c_char_p, vp, i64], make_function)
        def make_method(obj, name, cfunc_ptr, ident):
            fa = self._register_cfunc(cstr(name), cfunc_ptr, ident)
            if tag_of(obj) == T_OBJECT:
                self.methods[payload(obj)][cstr(name)] = fa
            return fa
        cb("bvnrt_make_method", u64, [u64, ctypes.c_char_p, vp, i64], make_method)
        cb("bvnrt_bind_method", u64, [u64, ctypes.c_char_p],
           lambda o, n: self.methods[payload(o)].get(cstr(n), pack(T_UNDEF, 0)) if tag_of(o) == T_OBJECT else pack(T_UNDEF, 0))
        cb("bvnrt_debug_set_method", None, [u64, ctypes.c_char_p, u64],
           lambda o, n, fa: self.methods[payload(o)].__setitem__(cstr(n), fa) if tag_of(o) == T_OBJECT else None)

        def call_function(fn_atom, self_atom, argc, argv):
            if self.thrown[0] is not None:
                return pack(T_UNDEF, 0)
            if tag_of(fn_atom) == T_FUNCTION:
                args = [argv[i] for i in range(argc)] if argv else []
                if tag_of(self_atom) in (T_UNDEF, T_NULL):
                    self_atom = self._get_global()
                return self.functions[payload(fn_atom)](self_atom, argc, args)
            return pack(T_UNDEF, 0)
        cb("bvnrt_call_function", u64, [u64, u64, i32, ap64], call_function)

        def numeric_builtin(holder, kind):
            if kind not in (1, 2, 3) or holder != self._get_global():
                return 0
            h = payload(holder)
            n = ("", "int", "uint", "Number")[kind]
            return int(n not in self.methods[h] and n not in self.objects[h]
                       and "__py_" + n not in self.objects[h])
        cb("bvnrt_numeric_builtin", i32, [u64, i32], numeric_builtin)

        def call_method(obj, name, argc, argv):
            if tag_of(obj) in (T_OBJECT, T_CLASS):
                h = payload(obj)
                n = cstr(name)
                fa = self.methods[h].get(n)
                if fa is None:
                    fa = self.objects[h].get(n)
                if fa is not None and tag_of(fa) == T_FUNCTION:
                    args = [argv[i] for i in range(argc)] if argv else []
                    return self.functions[payload(fa)](obj, argc, args)
                # 动态回调：调用对象上挂的 Python 可调用（用于宿主接口）
                py = self.objects[h].get(f"__py_{n}")
                if py is not None:
                    args = [argv[i] for i in range(argc)] if argv else []
                    return py(obj, args)
                if n in ("int", "uint", "Number") and numeric_builtin(obj, 1 + ("int", "uint", "Number").index(n)):
                    value = argv[0] if argc else pack(T_INT, 0)
                    if n == "Number":
                        return from_double(self.as_number(value))
                    return pack(T_INT if n == "int" else T_UINT, self.as_int(value) & 0xffffffff)
            return pack(T_UNDEF, 0)
        cb("bvnrt_call_method", u64, [u64, ctypes.c_char_p, i32, ap64], call_method)
        cb("bvnrt_call_method_dyn", u64, [u64, u64, i32, ap64],
           lambda obj, key, argc, argv: call_method(obj, self.to_string(key).encode(), argc, argv))

        def construct(base, cls_name, argc, argv):
            name = cstr(cls_name) or "Object"
            args = [argv[i] for i in range(argc)] if argv else []
            cls = self.classes.get(name)
            if cls is None:
                cls = self.classes.get(name.split(":")[-1])
            if cls is not None:
                return self.instantiate(cls, args)
            # 无类定义：退回空对象
            return self.new_object(name)
        cb("bvnrt_construct", u64, [u64, ctypes.c_char_p, i32, ap64], construct)
        cb("bvnrt_construct_dyn", u64, [u64, u64, i32, ap64],
           lambda obj, key, argc, argv: construct(obj, self.to_string(key).encode(), argc, argv))

        # 运算
        cb("bvnrt_op_add", u64, [u64, u64], self._op_add)
        cb("bvnrt_op_sub", u64, [u64, u64], self._op_sub)
        cb("bvnrt_op_mul", u64, [u64, u64], self._op_mul)
        cb("bvnrt_op_div", u64, [u64, u64], lambda a, b: from_double(self.as_number(a) / self.as_number(b)))
        cb("bvnrt_op_mod", u64, [u64, u64], lambda a, b: from_double(math.fmod(self.as_number(a), self.as_number(b))))
        cb("bvnrt_op_band", u64, [u64, u64], lambda a, b: pack(T_INT, (self.as_int(a) & self.as_int(b)) & 0xFFFFFFFF))
        cb("bvnrt_op_bor", u64, [u64, u64], lambda a, b: pack(T_INT, (self.as_int(a) | self.as_int(b)) & 0xFFFFFFFF))
        cb("bvnrt_op_bxor", u64, [u64, u64], lambda a, b: pack(T_INT, (self.as_int(a) ^ self.as_int(b)) & 0xFFFFFFFF))
        cb("bvnrt_op_shl", u64, [u64, u64], lambda a, b: pack(T_INT, (self.as_int(a) << (self.as_int(b) & 31)) & 0xFFFFFFFF))
        cb("bvnrt_op_shr", u64, [u64, u64], lambda a, b: pack(T_INT, (self.as_int(a) >> (self.as_int(b) & 31)) & 0xFFFFFFFF))
        cb("bvnrt_op_ushr", u64, [u64, u64], lambda a, b: pack(T_UINT, (self.as_int(a) & 0xFFFFFFFF) >> (self.as_int(b) & 31)))
        cb("bvnrt_op_not", u64, [u64], lambda a: pack(T_BOOL, 0 if self.as_bool(a) else 1))
        cb("bvnrt_op_bnot", u64, [u64], lambda a: pack(T_INT, (~self.as_int(a)) & 0xFFFFFFFF))
        cb("bvnrt_op_neg", u64, [u64], lambda a: from_double(-self.as_number(a)))
        cb("bvnrt_op_equals", u64, [u64, u64], self._op_equals)
        cb("bvnrt_op_ne", u64, [u64, u64], lambda a, b: pack(T_BOOL, 0 if self.as_bool(self._op_equals(a, b)) else 1))
        def _strict_eq(a, b):
            if tag_of(a) <= T_UINT and tag_of(b) <= T_UINT:
                return self.as_number(a) == self.as_number(b)
            if a == b:
                return True
            # AS3 字符串值语义：同内容不同 atom 的字符串严格相等
            if tag_of(a) == T_STRING and tag_of(b) == T_STRING:
                return self.str_value(a) == self.str_value(b)
            return False
        cb("bvnrt_op_stricteq", u64, [u64, u64], lambda a, b: pack(T_BOOL, 1 if _strict_eq(a, b) else 0))
        cb("bvnrt_op_strictne", u64, [u64, u64], lambda a, b: pack(T_BOOL, 0 if _strict_eq(a, b) else 1))
        def comparable(a, b):
            if tag_of(a) == T_STRING and tag_of(b) == T_STRING:
                return tuple(self.str_value(v).encode("utf-16-be", "surrogatepass") for v in (a, b))
            return self.as_number(a), self.as_number(b)

        def compare(op):
            return lambda a, b: pack(T_BOOL, int(op(*comparable(a, b))))
        cb("bvnrt_op_lt", u64, [u64, u64], compare(operator.lt))
        cb("bvnrt_op_gt", u64, [u64, u64], compare(operator.gt))
        cb("bvnrt_op_le", u64, [u64, u64], compare(operator.le))
        cb("bvnrt_op_ge", u64, [u64, u64], compare(operator.ge))
        cb("bvnrt_to_i32", i32, [u64], lambda a: int(self.as_number(a)) & 0xFFFFFFFF if False else self._to_i32(a))

        # 词法作用域链与显示列表的 parent 互相独立。
        def undefined_binding(name):
            if self.thrown[0] is None:
                err = self.new_object("ReferenceError")
                self.objects[payload(err)]["errorID"] = pack(T_INT, 1065)
                self.objects[payload(err)]["message"] = self.make_string("Error #1065: Variable " + name + " is not defined.")
                self.thrown[0] = err

        def scope_lookup(scope_ptr, scope_count, name_ptr, strict=False, fallback=None):
            # scope_ptr 是 i64* 指向数组（从下标 0 起是 push 顺序）
            name = cstr(name_ptr)
            if scope_ptr:
                arr = ctypes.cast(scope_ptr, ctypes.POINTER(ctypes.c_uint64))
                for i in range(scope_count - 1, -1, -1):
                    obj = scope_value(int(arr[i]))
                    v = self._lookup_prop_chain(obj, name)
                    if v is not None:
                        return v
            ci = self.classes.get(name)
            if ci is None:
                ci = self.classes.get(name.replace(":", ".").split(".")[-1])
            if ci is not None:
                return ci
            v = self._lookup_prop_chain(self._get_global(), name)
            if v is not None:
                return v
            if name in self.global_props:
                return self.global_props[name]
            if fallback:
                return scope_lookup(None, 0, fallback, strict)
            if strict and self.thrown[0] is None:
                if name == "NaN":
                    return from_double(float("nan"))
                if name == "Infinity":
                    return from_double(float("inf"))
                if name != "undefined":
                    undefined_binding(name)
            return pack(T_UNDEF, 0)

        cb("bvnrt_getlex", u64, [i32, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_char_p],
           lambda cnt, nm, arr, fallback: scope_lookup(arr, cnt, nm, True, fallback))

        cb("bvnrt_scope_lookup_or_global", u64, [i32, ctypes.c_char_p, ctypes.c_void_p],
           lambda cnt, nm, arr: scope_lookup(arr, cnt, nm))

        def find_prop_holder(scope_ptr, scope_count, name_ptr, is_strict):
            name = cstr(name_ptr)
            arr = ctypes.cast(scope_ptr, ctypes.POINTER(ctypes.c_uint64)) if scope_ptr and scope_count else None
            if arr:
                for i in range(scope_count - 1, -1, -1):
                    obj = scope_value(int(arr[i]))
                    if self._lookup_prop_chain(obj, name) is not None:
                        return obj
            # 全局查
            g = self._get_global()
            if self._lookup_prop_chain(g, name) is not None or name in self.global_props:
                return g
            if name in self.classes or name in ("Object",):
                # 内建/全局类：返回一个带该属性的 Global 投影对象：直接把类绑定到 global 对象
                cls = self.classes.get(name)
                if cls is not None:
                    if name not in self.objects[payload(g)]:
                        self.objects[payload(g)][name] = cls
                    return g
            if is_strict:
                undefined_binding(name)
            return g
        cb("bvnrt_find_prop_holder", u64, [i32, ctypes.c_char_p, ctypes.c_void_p, i32],
           lambda cnt, nm, arr, strict: find_prop_holder(arr, cnt, nm, strict))
        cb("bvnrt_find_prop_holder_dyn", u64, [i32, u64, ctypes.c_void_p, i32],
           lambda cnt, key, arr, strict: find_prop_holder(arr, cnt, self.to_string(key).encode(), strict))

        def bind_method_for(obj, name_ptr):
            if name_ptr == b"" and tag_of(obj) == T_OBJECT and self.obj_class[payload(obj)] == "XML":
                return self.objects[payload(obj)].get("__childrenList", pack(T_UNDEF, 0))
            return self._lookup_prop_chain(obj, cstr(name_ptr)) or pack(T_UNDEF, 0)
        cb("bvnrt_get_property_chain", u64, [u64, ctypes.c_char_p], lambda o, n: bind_method_for(o, n))

        def qualified_key(ns, key):
            from compiler.avm2.member_names import uri_key, BUILTIN
            if tag_of(ns) == T_OBJECT:
                ns = self.objects[payload(ns)].get("uri", pack(T_UNDEF, 0))
            if tag_of(ns) != T_STRING:
                return type_failure(1004)
            uri = self.to_string(ns)
            return key if not uri or uri == BUILTIN else self.make_string(uri_key(uri, self.to_string(key)))
        cb("bvnrt_qualified_key", u64, [u64, u64], qualified_key)

        def get_descendants(obj, key, ns, flags):
            missing = pack(T_UNDEF, 0)
            if tag_of(obj) in (T_NULL, T_UNDEF):
                return type_failure(1009 if tag_of(obj) == T_NULL else 1010)
            if self._xml_kind(obj) is None:
                if not flags & 8:
                    return type_failure(1016)
                if self.thrown[0] is None:
                    error = self.new_object("ReferenceError")
                    self.objects[payload(error)].update(name=self.make_string("ReferenceError"),
                                                        errorID=pack(T_INT, 1081))
                    self.thrown[0] = error
                return missing
            wanted = self.to_string(key)
            attributes = flags & 1 or wanted.startswith("@")
            any_uri = flags & 2 or (wanted == "*" and tag_of(ns) not in (T_STRING, T_OBJECT))
            wanted = wanted.removeprefix("@")
            uri = self.to_string(ns) if tag_of(ns) in (T_OBJECT, T_STRING) else ""
            def matches(local, actual):
                return ((wanted == "*" or wanted == local.rsplit(":", 1)[-1]) and
                        (any_uri or actual == uri or (flags & 4 and not actual)))

            nodes, path = [], set()
            work = [(v, True, False) for v in reversed(self._xml_items(obj))]
            while work:
                item, root, leave = work.pop()
                if leave:
                    path.discard(item)
                    continue
                if item in path or self._xml_kind(item) != "XML":
                    continue
                fields = self.objects[payload(item)]
                if attributes:
                    for name, value in list(fields.items()):
                        if not name.startswith("@") or tag_of(value) != T_STRING:
                            continue
                        local = name[1:]
                        ns_key = "__xmlns:" + local.split(":")[0]
                        actual = self.to_string(fields[ns_key]) if ":" in local and ns_key in fields else ""
                        if not matches(local, actual):
                            continue
                        cache = "__attribute:" + local
                        if cache not in fields:
                            fields[cache] = self.new_object("XML")
                        child = self.objects[payload(fields[cache])]
                        child.update(tag=self.make_string(local), text=value, __markup=value,
                                     __attribute=pack(T_BOOL, 1))
                        if actual:
                            child["__uri"] = self.make_string(actual)
                        nodes.append(fields[cache])
                elif not root and matches(self.to_string(fields.get("tag", missing)),
                                          self.to_string(fields["__uri"]) if "__uri" in fields else ""):
                    nodes.append(item)
                if not flags & 8:
                    path.add(item)
                    work.append((item, False, True))
                    children = self._xml_items(fields.get("__childrenList", missing))
                    work.extend((v, False, False) for v in reversed(children))
            result = self.new_object("XMLList")
            self.objects[payload(result)].update({str(i): v for i, v in enumerate(nodes)})
            self.objects[payload(result)]["length"] = pack(T_INT, len(nodes))
            return result
        cb("bvnrt_get_descendants", u64, [u64, u64, u64, i32], get_descendants)

        def get_property_dxns(obj, name, key, ns):
            def values(value):
                if tag_of(value) != T_OBJECT:
                    return []
                if self.obj_class[payload(value)] == "XML":
                    return [value]
                fields = self.objects[payload(value)]
                return [fields[str(i)] for i in range(len(fields)) if str(i) in fields]
            if (tag_of(obj) == T_OBJECT and self.obj_class[payload(obj)] in ("XML", "XMLList")
                    and tag_of(ns) == T_STRING and self.to_string(ns) and (name or tag_of(key) == T_STRING)):
                local = cstr(name) if name else self.to_string(key)
                matches = []
                for node in values(obj):
                    if tag_of(node) != T_OBJECT:
                        continue
                    children = self.objects[payload(node)].get("__childrenList", pack(T_UNDEF, 0))
                    for child in values(children):
                        if tag_of(child) != T_OBJECT:
                            continue
                        fields = self.objects[payload(child)]
                        tag = self.to_string(fields.get("tag", pack(T_UNDEF, 0)))
                        uri = fields.get("__uri")
                        if tag.rsplit(":", 1)[-1] == local and (uri is None or self.to_string(uri) == self.to_string(ns)):
                            matches.append(child)
                if matches:
                    result = self.new_object("XMLList")
                    self.objects[payload(result)].update({str(i): v for i, v in enumerate(matches)})
                    self.objects[payload(result)]["length"] = pack(T_INT, len(matches))
                    return result
            return bind_method_for(obj, name) if name is not None else get_prop_dyn(obj, key)
        cb("bvnrt_get_property_dxns", u64, [u64, ctypes.c_char_p, u64, u64], get_property_dxns)

        # 调试辅助
        cb("bvnrt_debug_kind", ctypes.c_char_p, [u64], lambda v: self.kind_name(v))
        cb("bvnrt_debug_number", dbl, [u64], lambda v: self.as_number(v))
        cb("bvnrt_debug_string", ctypes.c_char_p, [u64], lambda v: self.to_string(v).encode("utf-8"))
        cb("bvnrt_debug_get_property", u64, [u64, ctypes.c_char_p], get_prop)
        cb("bvnrt_debug_has_property", i32, [u64, ctypes.c_char_p],
           lambda o, n: 1 if tag_of(o) == T_OBJECT and cstr(n) in self.objects[payload(o)] else 0)
        cb("bvnrt_debug_new_object", u64, [], lambda: self.new_object("Object"))
        cb("bvnrt_debug_string_atom", u64, [ctypes.c_char_p], lambda p: self.make_string(cstr(p)))
        cb("bvnrt_debug_make_function", u64, [ctypes.c_char_p, vp, i64], make_function)

    def _lookup_prop_chain(self, obj: int, name: str):
        # DisplayObject.parent is unrelated to the property search order.
        if tag_of(obj) not in (T_OBJECT, T_CLASS):
            return None
        cur = obj
        h = payload(cur)
        if name in self.objects[h]:
            v = self.objects[h][name]
            if tag_of(v) == T_FUNCTION and name in self.methods[h]:
                return self._bind_method(cur, v)
            return v
        if name in self.methods[h]:
            return self._bind_method(cur, self.methods[h][name])
        # activation / trait 槽名 -> slot 数组
        sn = self.slot_names.get(h)
        if sn and name in sn:
            sl = self.slot_arrays.get(h)
            sid = sn[name]
            if sl is not None and 0 <= sid < len(sl):
                return sl[sid]
        # 类链方法（实例对象没有复制方法时兜底）
        qn = self.obj_class[h] if h < len(self.obj_class) else ""
        curcls = qn
        for _ in range(16):
            catom = self.classes.get(curcls)
            if catom is None: break
            cm = self.methods[payload(catom)]
            if name in cm:
                return self._bind_method(cur, cm[name])
            meta = getattr(self, "class_meta", {}).get(curcls)
            if not meta: break
            curcls = meta.get("super", "")
            if not curcls: break
        return None

    # ---- 类模型 -----------------------------------------------------------
    def register_class(self, name: str, ctor, methods: dict | None = None,
                       static_methods: dict | None = None) -> int:
        """注册一个 AS3 类。

        ctor: callable(self_atom, argc, args)->atom（编译出的 iinit）或 None（默认构造）。
        methods: {方法名: callable} 实例方法（callable 接收 (self_atom, argc, args)）。
        static_methods: {方法名: callable} 静态方法（self_atom 为类本身）。
        """
        if not hasattr(self, "class_methods"):
            self.class_methods = {}
            self.class_statics = {}
        # 内建类与 SWF 定义的类都使用 T_CLASS，实例仍使用 T_OBJECT。
        cls_obj = pack(T_CLASS, payload(self.new_object(name)))
        meth_atoms = {}
        for mn, fn in (methods or {}).items():
            meth_atoms[mn] = self._add_function(fn, mn)
            self.methods[payload(cls_obj)][mn] = meth_atoms[mn]
        for mn, fn in (static_methods or {}).items():
            fa = self._add_function(fn, mn)
            self.methods[payload(cls_obj)][mn] = fa
        self.class_methods[cls_obj] = meth_atoms
        self.class_ctor = getattr(self, "class_ctor", {})
        self.class_ctor[cls_obj] = ctor
        self.classes[name] = cls_obj
        # 短名也可查
        self.classes.setdefault(name.split(":")[-1], cls_obj)
        return cls_obj

    def instantiate(self, cls_obj: int, args: list[int]) -> int:
        qname = self.obj_class[payload(cls_obj)]
        obj = self.new_object(qname)
        # 拷贝类及父类的方法（父类先，本类后）
        chain = []
        cur = qname
        for _ in range(32):
            chain.append(cur)
            meta = getattr(self, "class_meta", {}).get(cur)
            if not meta: break
            cur = meta.get("super", "")
            if not cur: break
        for nm in reversed(chain):
            catom = self.classes.get(nm)
            if catom is None: continue
            for mn, fa in self.methods[payload(catom)].items():
                self.methods[payload(obj)][mn] = fa
        # 槽位数组
        maxslot = 0
        for nm in chain:
            meta = getattr(self, "class_meta", {}).get(nm)
            if meta:
                for s in meta.get("slots", {}).values(): maxslot = max(maxslot, s)
        if not hasattr(self, "slot_arrays"): self.slot_arrays = {}
        self.slot_arrays[payload(obj)] = [pack(T_UNDEF, 0)] * (maxslot + 1)
        ctor = getattr(self, "class_ctor", {}).get(cls_obj)
        if ctor is not None:
            ctor(obj, len(args), args)
        return obj

    def _get_global(self) -> int:
        if not self.global_handle:
            self.global_handle = self.new_object("Global")
            self._global_props_handle = self.global_handle
        return self.global_handle

    def kind_name(self, v: int) -> bytes:
        t = tag_of(v)
        return {T_DOUBLE: b"number", T_INT: b"int", T_UINT: b"uint", T_BOOL: b"bool",
                T_NULL: b"null", T_UNDEF: b"undefined", T_STRING: b"string",
                T_OBJECT: b"object", T_FUNCTION: b"function", T_ARRAY: b"array"}.get(t, b"?")

    def _register_cfunc(self, name: str, cfunc_ptr, ident) -> int:
        """把 C 回调指针包装成 Python 可调用的函数 atom。"""
        C_T = ctypes.CFUNCTYPE(ctypes.c_uint64, ctypes.c_void_p, ctypes.c_int32, ctypes.POINTER(ctypes.c_uint64))
        raw = C_T(cfunc_ptr)

        def invoke(self_atom, argc, args):
            arr = (ctypes.c_uint64 * max(1, argc))(*args)
            r = raw(ctypes.c_void_p(self_atom), argc, arr)
            return int(r)
        return self._add_function(invoke, name)

    def _add_function(self, fn, name="") -> int:
        self.functions.append(fn)
        return pack(T_FUNCTION, len(self.functions) - 1)

    def _bind_method(self, receiver: int, method_atom: int) -> int:
        """返回绑定到 receiver 的方法函子（缓存复用）。"""
        if not hasattr(self, "_bound_cache"):
            self._bound_cache = {}
        key = (receiver, method_atom)
        cached = self._bound_cache.get(key)
        if cached is not None:
            return cached
        target = self.functions[payload(method_atom)]

        def bound(self_atom, argc, args):
            return target(receiver, argc, args)

        atom = self._add_function(bound, "bound")
        self._bound_cache[key] = atom
        return atom

    def register_native_function(self, name: str, c_addr: int) -> int:
        """注册 LLVM 编译出的函数地址为标准 (self, argc, argv) 形式。"""
        C_T = ctypes.CFUNCTYPE(ctypes.c_uint64, ctypes.c_void_p, ctypes.c_int32, ctypes.POINTER(ctypes.c_uint64))
        raw = C_T(c_addr)

        def invoke(self_atom, argc, args):
            arr = (ctypes.c_uint64 * max(1, argc))(*args)
            return int(raw(ctypes.c_void_p(self_atom), argc, arr))
        return self._add_function(invoke, name)

    def register_method(self, obj: int, name: str, fn_atom: int) -> None:
        if tag_of(obj) == T_OBJECT:
            self.methods[payload(obj)][name] = fn_atom

    def register_py_method(self, obj: int, name: str, fn) -> None:
        """宿主接口：在对象上挂 Python 可调用（作为方法被 AS3 调用）。"""
        if tag_of(obj) == T_OBJECT:
            self.objects[payload(obj)][f"__py_{name}"] = fn

    # ---- 运算实现 ---------------------------------------------------------
    def _to_i32(self, a) -> int:
        try:
            v = int(self.as_number(a))
        except Exception:
            v = 0
        v &= 0xFFFFFFFF
        if v >= 0x80000000:
            v -= 0x100000000
        return v

    def _op_add(self, a, b):
        if tag_of(a) == T_STRING or tag_of(b) == T_STRING:
            return self.make_string(self.to_string(a) + self.to_string(b))
        if tag_of(a) not in (T_INT, T_UINT) or tag_of(b) not in (T_INT, T_UINT):
            return from_double(self.as_number(a) + self.as_number(b))
        return pack(T_INT, (self.as_int(a) + self.as_int(b)) & 0xFFFFFFFF)

    def _op_sub(self, a, b):
        if tag_of(a) not in (T_INT, T_UINT) or tag_of(b) not in (T_INT, T_UINT):
            return from_double(self.as_number(a) - self.as_number(b))
        return pack(T_INT, (self.as_int(a) - self.as_int(b)) & 0xFFFFFFFF)

    def _op_mul(self, a, b):
        if tag_of(a) not in (T_INT, T_UINT) or tag_of(b) not in (T_INT, T_UINT):
            return from_double(self.as_number(a) * self.as_number(b))
        return pack(T_INT, (self.as_int(a) * self.as_int(b)) & 0xFFFFFFFF)

    @staticmethod
    def _signed32(v: int) -> int:
        p = payload(v) & 0xFFFFFFFF
        return p - 0x100000000 if p & 0x80000000 else p

    def _op_equals(self, a, b):
        ta, tb = tag_of(a), tag_of(b)
        if self._xml_kind(a) == "XMLList" or self._xml_kind(b) == "XMLList":
            if self._xml_kind(a) != "XMLList":
                a, b = b, a
            items = self._xml_items(a)
            if self._xml_kind(b) == "XMLList":
                other = self._xml_items(b)
                return pack(T_BOOL, int(len(items) == len(other) and all(
                    self.as_bool(self._op_equals(x, y)) for x, y in zip(items, other)
                    if self._xml_kind(x) == self._xml_kind(y) == "XML")))
            if len(items) == 1 and self._xml_kind(items[0]) == "XML":
                return self._op_equals(items[0], b)
            return pack(T_BOOL, int(not items and tag_of(b) == T_UNDEF))
        if self._xml_kind(a) or self._xml_kind(b):
            if ta in (T_NULL, T_UNDEF) or tb in (T_NULL, T_UNDEF):
                return pack(T_BOOL, 0)
            if ta <= T_BOOL or tb <= T_BOOL:
                return pack(T_BOOL, int(self.as_number(self.make_string(self.to_string(a)) if ta == T_OBJECT else a) ==
                                        self.as_number(self.make_string(self.to_string(b)) if tb == T_OBJECT else b)))
            return pack(T_BOOL, int(self.to_string(a) == self.to_string(b)))
        if ta in (T_INT, T_UINT, T_DOUBLE, T_BOOL) and tb in (T_INT, T_UINT, T_DOUBLE, T_BOOL):
            return pack(T_BOOL, 1 if self.as_number(a) == self.as_number(b) else 0)
        return pack(T_BOOL, 1 if a == b else 0)

    def throw_type_error(self, msg: str):
        err = self.new_object("TypeError")
        self.objects[payload(err)]["message"] = self.make_string(msg)
        self.thrown[0] = err

    # ---- 符号表 -----------------------------------------------------------
    def symbols(self) -> dict[str, int]:
        return dict(self._syms)

    def install(self, add_symbol) -> None:
        for name, addr in self._syms.items():
            add_symbol(name, addr)
