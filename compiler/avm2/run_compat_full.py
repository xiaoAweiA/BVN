"""完整兼容性测试：把 CompatTest.run()（AS3 编译出的 ABC）编译成 LLVM 原生代码并执行。

测试内容（对应项目要求）：
- 两个一护实例（普通 / 卍解）各自保存自己的控制器回调和动作表
- 交错执行 frameNormal / frameBankai，要求彼此不串扰
- 普通 k1 power == 40，卍解 k1 power == 30
- 普通 kj2 hity == -10.5（double 精度不丢失）

用法：python compiler/bvncc.py run path/to/compat_full.swf
"""
from __future__ import annotations

import ctypes
import argparse
import sys

import llvmlite.ir as ir
import llvmlite.binding as llvm


from compiler.avm2.abc_parser import parse_abc, iter_swf_abc
from compiler.avm2.as3rt import As3Runtime, payload, tag_of, T_OBJECT, T_FUNCTION, T_UNDEF, T_STRING, T_INT, T_DOUBLE, pack
from compiler.avm2 import llvm_codegen as cg


class NativeClassLoader:
    def __init__(self, swf_path: str):
        llvm.initialize_all_targets()
        llvm.initialize_all_asmprinters()
        self.rt = As3Runtime()
        self.rt.install(llvm.add_symbol)
        with open(swf_path, "rb") as swf:
            raw = swf.read()
        blocks = iter_swf_abc(raw)
        name, dat = blocks[0]
        self.abc = parse_abc(dat)
        self.mod = ir.Module(name="abc_0")
        self.mc = cg.MethodCompiler(self.abc, self.rt, 0, self.mod, prefix="a0_")
        for body in self.abc.method_bodies:
            try:
                self.mc.compile_method(body.method_index)
            except cg.CodegenError as e:
                print(f"[warn] method {body.method_index}: {e}")
        self.engine = None

    def link(self):
        m = llvm.parse_assembly(str(self.mod))
        m.verify()
        self.engine = llvm.create_mcjit_compiler(
            m, llvm.Target.from_default_triple().create_target_machine())
        self.engine.finalize_object()
        self.engine.run_static_constructors()
        return self

    def native(self, method_index: int):
        fn = self.mc.compiled[method_index]
        addr = self.engine.get_function_address(fn.name)
        NT = ctypes.CFUNCTYPE(ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint64,
                              ctypes.c_int32, ctypes.POINTER(ctypes.c_uint64))

        def call(self_atom: int, args: list[int]) -> int:
            arr = (ctypes.c_uint64 * max(1, len(args)))(*args)
            return int(NT(addr)(ctypes.c_uint64(self_atom), ctypes.c_uint64(0),
                               ctypes.c_int32(len(args)), arr))

        def call3(self_atom: int, argc: int, args: list[int]) -> int:
            return call(self_atom, args[:argc] if argc else [])

        return call3

    def register_all_classes(self):
        """根据 ABC 的 instance/class 定义把类注册到运行时。"""
        abc, rt, mc = self.abc, self.rt, self.mc
        for ci, inst in enumerate(abc.instances):
            if inst is None:
                continue
            cls_name = abc.mn_qname(inst.name)
            instance_methods: dict[str, object] = {}
            for tr in inst.traits:
                if tr.kind in (1, 2, 3):
                    fn = mc.compiled.get(tr.method_index)
                    if fn is not None:
                        instance_methods[abc.mn_name(tr.name)] = self.native(tr.method_index)
            # 实例初始化：iinit 方法（可能调用 constructsuper）
            # 构造器调用顺序：先父类，再自身字段；这里注册时由 instantiate 调 iinit
            ctor_fn = None
            if inst.init_method and inst.init_method in mc.compiled:
                init_native = self.native(inst.init_method)
                ctor_fn = lambda self_atom, argc, args, f=init_native: f(self_atom, argc, args)
            # 静态方法（class static_traits）
            static_methods: dict[str, object] = {}
            cls_info = abc.classes[ci] if ci < len(abc.classes) else None
            if cls_info is not None:
                for tr in cls_info.traits:
                    if tr.kind in (1, 2, 3) and tr.method_index in mc.compiled:
                        static_methods[abc.mn_name(tr.name)] = self.native(tr.method_index)
            rt.register_class(cls_name, ctor_fn, instance_methods, static_methods)
        return self


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("swf", help="SWF defining CompatTest.run")
    path = parser.parse_args().swf
    nl = NativeClassLoader(path).link().register_all_classes()
    rt = nl.rt
    abc = nl.abc

    # 找到 CompatTest.run 的 method index
    run_mi = None
    for ci, inst in enumerate(abc.instances):
        if inst is not None and abc.mn_qname(inst.name).endswith("CompatTest"):
            for tr in abc.classes[ci].traits:
                if abc.mn_name(tr.name) == "run":
                    run_mi = tr.method_index
    assert run_mi is not None, "CompatTest.run not found"
    run_native = nl.native(run_mi)
    result_atom = run_native(0, 0, [])
    print("run() returned atom:", type(result_atom), hex(result_atom) if isinstance(result_atom, int) else result_atom)
    if tag_of(result_atom) != T_OBJECT:
        print("ERROR: result is not object, tag=", tag_of(result_atom))
        sys.exit(1)
    res = rt.objects[payload(result_atom)]
    def num(name):
        v = res.get(name)
        return rt.as_number(v) if v is not None else None
    def text(name):
        v = res.get(name)
        return rt.to_string(v) if v is not None else None

    print("normalPower =", num("normalPower"))
    print("normalHity  =", num("normalHity"))
    print("bankaiPower =", num("bankaiPower"))
    print("bankaiHity  =", num("bankaiHity"))
    print("normalTag   =", text("normalTag"))
    print("bankaiTag   =", text("bankaiTag"))

    ok = (num("normalPower") == 40 and abs(num("normalHity") - (-10.5)) < 1e-9
          and num("bankaiPower") == 30 and text("normalTag") == "normal" and text("bankaiTag") == "bankai")
    print("RESULT:", "PASS" if ok else "FAIL")
    sys.exit(0 if ok else 1)
