"""AOT 构建：把 SWF 的全部 AS3 方法编译为原生 ELF 目标文件 + 类清单。

流程：
  SWF → ABC → IR → LLVM IR → llvmlite TargetMachine.emit_object() → ELF64 可重定位对象
  → data/aot/<id>.obj + data/aot/<id>.json（类/方法索引清单）

Host 的 C++ 运行时（bvn_as3rt.lib）负责映射对象、重定位 bvnrt_* 符号并直接回调本机代码。
"""
from __future__ import annotations

import gc
import hashlib
import json
import math
import os
import sys
import time

from compiler import ROOT

import llvmlite.ir as ir
import llvmlite.binding as llvm

from compiler.avm2.abc_parser import TRAIT_CLASS, TRAIT_FUNCTION, TRAIT_METHOD, parse_abc, iter_swf_abc
from compiler.avm2 import llvm_codegen as cg
from compiler.avm2.as3rt import As3Runtime, BOX
from compiler.avm2.aot_bindings import Lexicals
from compiler.avm2.member_names import member_names, MEMBER_NAMESPACES
from compiler.avm2.aot_compat import FRAME_ERRORS, NUMERIC_CONVERSIONS, REFERENCE_CONVERSIONS, LEXICAL_CALLS, INTEGER_PRODUCTS, PROPERTY_WRITES


def _small_target():
    # Force ELF even with a Windows target: the native runtime expects the
    # Windows x64 ABI in an ELF object. llvmlite otherwise chooses COFF for
    # the small code model. Keep other native targets on the original path.
    triple = llvm.get_default_triple()
    if triple == "x86_64-pc-windows-msvc" and os.environ.get("BVN_AOT_COMPACT", "1") == "1":
        return llvm.Target.from_triple(triple + "-elf").create_target_machine(
            reloc="pic", codemodel="small")
    return None


def _compact_imports(module):
    # Indirect through the module's immutable table. The VM can live more
    # than 2 GiB away and different VMs can share the same on-disk object.
    for fn in module.functions:
        if fn.is_declaration and fn.name.startswith("bvnrt_"):
            fn.attributes.add("nonlazybind")


def _lower_atoms(module, compact=False):
    """Inline the pure value operations shared with bvn/as3_value.hpp."""
    word = ir.IntType(64)
    atom = lambda tag, payload=0: ir.Constant(word, BOX | (payload << 4) | tag)
    values = {"true":atom(3,1), "false":atom(3), "null":atom(4), "undefined":atom(5),
              "nan":ir.Constant(word,0x7ff8000000000000)}
    def body(name):
        fn=module.globals.get("bvnrt_"+name)
        if fn is None or not fn.is_declaration:
            return None
        fn.attributes.add("alwaysinline")
        fn.linkage="internal"
        return ir.IRBuilder(fn.append_basic_block("inline"))
    for op, value in values.items():
        b=body("push_"+op)
        if b:
            b.ret(value)
    for op, tag in (("int",1),("uint",2)):
        b=body("push_"+op)
        if not b:
            continue
        n=b.function.args[0]
        low=b.zext(n,word) if n.type.width==32 else b.and_(n,ir.Constant(word,0xffffffff))
        b.ret(b.or_(b.shl(low,ir.Constant(word,4)),atom(tag)))
    b=body("push_double")
    if b:
        # Constants fold to their exact IEEE-754 bits. Reserve boxed tags
        # even when the source constant is a NaN with a noncanonical payload.
        bits=b.bitcast(b.function.args[0],word)
        magnitude=b.and_(bits,ir.Constant(word,0x7fffffffffffffff))
        is_nan=b.icmp_unsigned(">",magnitude,ir.Constant(word,0x7ff0000000000000))
        b.ret(b.select(is_nan,values["nan"],bits))
    b=body("exception_pending")
    if b:
        # Imported mutable data, not a per-module snapshot. Every call that
        # can re-enter the VM may change this flag, including nested getters.
        if compact:
            cell=ir.GlobalVariable(module,ir.IntType(8).as_pointer(),name="bvnrt_exception_cell")
            cell.global_constant=True
            flag=b.load(cell)
        else:
            flag=ir.GlobalVariable(module,ir.IntType(8),name="bvnrt_exception_flag")
        b.ret(b.zext(b.load(flag),ir.IntType(32)))
    b=body("to_bool")
    if b:
        value=b.function.args[0]
        general=ir.Function(module,b.function.function_type,name="bvnrt_to_bool_general")
        # False, null and undefined are consecutive canonical atoms. A
        # genuine Number, noncanonical bool or String needs the VM coercion.
        falsy=b.icmp_unsigned("<=",b.sub(value,values["false"]),ir.Constant(word,2))
        truthy=b.icmp_unsigned("==",value,values["true"])
        with b.if_then(b.or_(falsy,truthy),likely=True):
            b.ret(b.zext(truthy,ir.IntType(32)))
        b.ret(b.call(general,[value]))
    b=body("is_not_undefined")
    if b:
        b.ret(b.zext(b.icmp_unsigned("!=",b.function.args[0],atom(5)),ir.IntType(32)))


def _optimize(module, tm):
    """Promote locals and operand stack values without changing FP semantics."""
    module.triple=tm.triple
    module.data_layout=str(tm.target_data)
    options=llvm.PipelineTuningOptions(speed_level=2)
    with llvm.create_pass_builder(tm,options) as builder:
        with llvm.create_new_module_pass_manager() as passes:
            passes.add_always_inliner_pass()
            for _ in range(2):
                passes.add_sroa_pass()
                passes.add_instruction_combine_pass()
                passes.add_simplify_cfg_pass()
            passes.add_aggressive_dce_pass()
            passes.run(module,builder)
    module.verify()


def _clean_dv(dv):
    # JSON 标准不支持 NaN/Infinity；非有限 double 默认值转为 null（运行时保持 undefined/NaN 语义）
    if isinstance(dv, float) and not math.isfinite(dv):
        return None
    return dv


def public_variables(abc, inst):
    """describeType.variable includes public instance variables, excluding const traits."""
    names = []
    for trait in inst.traits:
        if trait.kind != 0:
            continue
        namespace = abc.mn_at(trait.name).get("ns", 0)
        kind, name = abc.namespaces[namespace]
        if kind == 0x16 and not abc.str_at(name):  # public PackageNamespace
            names.append(abc.mn_name(trait.name))
    return names


def _slot_value(abc, tr):
    if tr.vindex:
        if tr.vkind == 0x08 and tr.vindex < len(abc.namespaces):
            return abc.str_at(abc.namespaces[tr.vindex][1])
        if tr.vkind == 0x01:
            return abc.str_at(tr.vindex)
        if tr.vkind == 0x03 and tr.vindex < len(abc.integers):
            return abc.integers[tr.vindex]
        if tr.vkind == 0x04 and tr.vindex < len(abc.uints):
            return abc.uints[tr.vindex]
        if tr.vkind == 0x06 and tr.vindex < len(abc.doubles):
            return _clean_dv(abc.doubles[tr.vindex])


def script_manifest(abc, compiled):
    """Export package functions in addition to the classes owned by each script."""
    scripts = []
    for index, script in enumerate(abc.scripts):
        if script is None:
            continue
        entry = {"index": index, "init": script.init_method,
                 "classes": [t.class_index for t in script.traits if t.kind == TRAIT_CLASS]}
        # A script initializer may be an empty returnvoid. Its function traits
        # are still in scope before the first call to a script or class initializer.
        methods = [[abc.mn_qname(t.name), t.method_index] for t in script.traits
                   if t.kind in (TRAIT_METHOD, TRAIT_FUNCTION) and t.method_index in compiled]
        if methods:
            entry["methods"] = methods
        # findpropstrict must see a declaration before initproperty assigns
        # to it. Distinct package names can have the same local part.
        slots = []
        for tr in script.traits:
            if tr.kind not in (0, 6):
                continue
            kind, value = tr.vkind, _slot_value(abc, tr)
            if not tr.vindex and tr.type_name:
                kind, value = {"int": (3, 0), "uint": (4, 0), "Boolean": (10, None),
                               "Number": (6, None)}.get(abc.mn_qname(tr.type_name), (12, None))
            slots.append([abc.mn_qname(tr.name), kind, value])
        if slots:
            entry["slots"] = slots
        scripts.append(entry)
    return scripts


def _class_manifest(abc, compiled, method_base, class_base, type_base, numeric_types, slot_types=None, keys=None):
    if keys is None:
        keys = member_names(abc)
    def traits_for(owner):
        methods, slots = [], []
        for tr in owner.traits:
            name = keys.get(tr.name) or abc.mn_name(tr.name)
            if tr.kind in (1, 2, 3) and tr.method_index in compiled:
                methods.append([name, tr.kind, method_base + tr.method_index, tr.slot_id])
            elif tr.kind in (0, 6):
                default = _slot_value(abc, tr)
                # A slot id belongs to its declaring class. Only the manifest's
                # pool-specific type id needs relocation, keeping zero as '*'.
                type_id = type_base + tr.type_name if tr.type_name else 0
                if type_id:
                    type_name = abc.mn_qname(tr.type_name)
                    if slot_types is not None:
                        slot_types[str(type_id)] = type_name
                    if type_name in ("Number", "int", "uint"):
                        numeric_types[str(type_id)] = type_name
                slots.append([name, tr.slot_id, type_id, tr.vkind, default])
        return methods, slots

    for ci, inst in enumerate(abc.instances):
        if inst is None:
            continue
        cls = abc.classes[ci]
        traits, slots = traits_for(inst)
        static_traits, static_slots = traits_for(cls)
        yield {
            "index": class_base + ci,
            "name": abc.mn_qname(inst.name),
            "instanceFlags": inst.flags,
            "namespaceKind": abc.namespaces[abc.mn_at(inst.name).get("ns", 0)][0],
            "super": abc.mn_qname(inst.super_name) if inst.super_name else "",
            "interfaces": [abc.mn_qname(i) for i in inst.interfaces if abc.mn_qname(i)],
            "ctor": method_base + inst.init_method,
            "cinit": method_base + cls.init_method,
            "traits": traits,
            "slots": slots,
            "publicVars": public_variables(abc, inst),
            "staticTraits": static_traits,
            "staticSlots": static_slots,
        }


def _compile_bodies(mc, bodies, method_base, failed, slot_reads, rejected, strict, defer_verify_errors):
    compiled = set()
    for body in bodies:
        try:
            try:
                mc.compile_method(body.method_index)
            except cg.VerificationError as exc:
                if not defer_verify_errors:
                    raise
                # Defer only proven AVM2 errors. Unsupported opcodes
                # and compiler failures still stop a strict build.
                mc.rejection_entry(body.method_index, exc.error_id)
                error = {"errorID": exc.error_id, "offset": exc.pc,
                         "class": mc._declaring_class(body.method_index)}
                if isinstance(exc, cg.StackOverflowError):
                    error.update(depth=exc.depth, maxStack=exc.limit)
                elif isinstance(exc, cg.StackUnderflowError):
                    error.update(depth=exc.depth, required=exc.required)
                else:
                    error["reason"] = FRAME_ERRORS[exc.error_id]
                rejected[str(method_base + body.method_index)] = error
            # Nothing in the AOT interpreter makes a direct call to a
            # sibling LLVM function. Its symbol is looked up at run time.
            # Freeze its IR in insertion order and release the graph now.
            fn = mc.compiled.pop(body.method_index)
            mc.module.globals[fn.name] = str(fn)
            compiled.add(body.method_index)
            if len(compiled) % 96 == 0:
                gc.collect(1)
        except Exception as e:  # noqa: BLE001
            if strict:
                raise RuntimeError(f"method {method_base + body.method_index}: {e}") from e
            failed[method_base + body.method_index] = str(e)
    if mc.lexicals:
        slot_reads.extend([method_base+i, slot, kind] for i, (slot, kind) in mc.lexicals.slot_reads.items()
                          if i in compiled and str(method_base+i) not in rejected)
    return compiled


def _assembly(mod, optimize, compact):
    if optimize:
        _lower_atoms(mod, compact=compact)
        if compact:
            _compact_imports(mod)
    return str(mod)


def _codegen(assembly, tm, optimize):
    m = llvm.parse_assembly(assembly)
    m.verify()
    if optimize:
        _optimize(m, tm)
    return m


def compile_unit(path, sha, name, first, stop, destination):
    """Build a consecutive set of bodies, with access to the full ABC scope."""
    raw = path.read_bytes()
    if hashlib.sha256(raw).hexdigest() != sha:
        raise ValueError("Source changed during compilation")
    blocks = iter_swf_abc(raw)
    if len(blocks) != 1:
        raise ValueError("Expected one ABC block")
    abc = parse_abc(blocks[0][1])
    del raw, blocks
    llvm.initialize_all_targets()
    llvm.initialize_all_asmprinters()
    rt = As3Runtime()
    rt.install(llvm.add_symbol)
    mod = ir.Module(name="aot_" + name)
    prefix = ("aot_" + name + "_").replace("-", "_")
    index = int(hashlib.sha1(name.encode("utf-8")).hexdigest()[:8], 16) & 0x7FFFFFFF
    mc = cg.MethodCompiler(abc, rt, index, mod, prefix=prefix)
    if os.environ.get("BVN_AOT_LINK", "1") != "0":
        mc.lexicals = Lexicals(abc, mc._member_names)
    reads, rejected = [], {}
    _compile_bodies(mc, abc.method_bodies[first:stop], 0, {}, reads, rejected, True, True)
    compact = _small_target()
    assembly = _assembly(mod, True, compact is not None)
    del mc, mod
    gc.collect()
    tm = compact or llvm.Target.from_default_triple().create_target_machine()
    code = _codegen(assembly, tm, True)
    destination.write_bytes(code.as_bitcode())
    return first, stop, destination, reads, rejected


def _link_units(units, tm):
    # Link in the SWF's method order, independent of worker completion
    # order. Class/script tables and the ABI stay per-movie.
    linked = None
    for _, _, path, _, _ in units:
        module = llvm.parse_bitcode(path.read_bytes())
        if module.triple != tm.triple:
            raise ValueError("Incompatible AOT partition")
        if linked is None:
            linked = module
        else:
            linked.link_in(module)
    linked.verify()
    return linked


def build(swf_rel: str, out_dir: str, id_hint: str = None, verbose: bool = True, *,
          source_name: str = None, strict: bool = False, defer_verify_errors: bool = False, units=None) -> dict:
    if defer_verify_errors and not strict:
        raise ValueError("deferred verification requires strict compilation")
    swf_path = swf_rel if os.path.isabs(swf_rel) else os.path.join(ROOT, swf_rel)
    raw = open(swf_path, "rb").read()
    sha = hashlib.sha256(raw).hexdigest()
    name = id_hint or os.path.splitext(os.path.basename(swf_path))[0]
    blocks = iter_swf_abc(raw)
    del raw
    return _build_blocks(blocks, sha, swf_path, out_dir, name, verbose,
                         source_name=source_name, strict=strict, defer_verify_errors=defer_verify_errors, units=units)


def _build_blocks(blocks, sha, swf_path, out_dir, name, verbose, *,
                  source_name, strict, defer_verify_errors, units=None):
    """Use the same code generator for SWF files and local corpus checks.

    The caller owns the block order and source digest. Corpus checks must
    write to an isolated test directory, never the installed movie cache.
    """
    if not blocks:
        raise RuntimeError("no DoABC in " + str(swf_path))
    if defer_verify_errors and not strict:
        raise ValueError("deferred verification requires strict compilation")
    llvm.initialize_all_targets()
    llvm.initialize_all_asmprinters()
    # 编译期仅需已注册的 bvnrt_* 符号地址（运行时由 C++ 导出的同名符号重定位）
    rt = As3Runtime()
    rt.install(llvm.add_symbol)
    prefix = ("aot_" + name + "_").replace("-", "_")
    mod = ir.Module(name="aot_" + name)
    abc_index = int(hashlib.sha1(name.encode("utf-8")).hexdigest()[:8], 16) & 0x7FFFFFFF
    # Keep the loader's single abcIndex per SWF. Methods and classes form
    # disjoint intervals, while each compiler reads its own constant pool.
    classes, scripts = [], []
    strings, failed, numeric_types, slot_types = {}, {}, {}, {}
    method_base = class_base = type_base = 0
    total = successful = 0
    rejected = {}
    slot_reads = []
    t0 = time.time()
    for block_index, (_, block) in enumerate(blocks):
        abc = parse_abc(block)
        mc = cg.MethodCompiler(abc, rt, abc_index, mod, prefix=prefix,
                               method_base=method_base, class_base=class_base)
        mc.block_index = block_index
        mc.cstr_cache = strings
        if os.environ.get("BVN_AOT_LINK", "1") != "0":
            mc.lexicals = Lexicals(abc, mc._member_names)
        if units:
            if len(blocks) != 1 or not strict:
                raise ValueError("A partitioned build requires one complete ABC block")
            compiled = {body.method_index for body in abc.method_bodies}
            expected = 0
            for first, stop, _, reads, errors in units:
                if first != expected or stop <= first:
                    raise ValueError("Missing or overlapping AOT partitions")
                expected = stop
                slot_reads.extend(reads)
                rejected.update(errors)
            if expected != len(abc.method_bodies):
                raise ValueError("Incomplete AOT partitions")
        else:
            compiled = _compile_bodies(mc, abc.method_bodies, method_base, failed, slot_reads,
                                       rejected, strict, defer_verify_errors)
        total += len(abc.method_bodies)
        successful += len(compiled)
        classes.extend(_class_manifest(abc, compiled, method_base, class_base, type_base, numeric_types, slot_types, mc._member_names))
        script_base = len(scripts)
        for entry in script_manifest(abc, compiled):
            entry["abcBlock"] = block_index
            entry["index"] += script_base
            entry["init"] += method_base
            entry["classes"] = [class_base + i for i in entry["classes"]]
            for pair in entry.get("methods", ()):
                pair[1] += method_base
            scripts.append(entry)
        method_base += len(abc.methods)
        class_base += len(abc.instances)
        type_base += len(abc.multinames)
    optimize = os.environ.get("BVN_AOT_OPT", "1") != "0"
    compact_tm = _small_target() if optimize else None
    tm = compact_tm or llvm.Target.from_default_triple().create_target_machine()
    if units:
        m = _link_units(units, tm)
    else:
        assembly = _assembly(mod, optimize, compact_tm is not None)
        del mc, mod, strings
        gc.collect()
        m = _codegen(assembly, tm, optimize)
        del assembly
    obj = tm.emit_object(m)
    os.makedirs(out_dir, exist_ok=True)
    obj_path = os.path.join(out_dir, f"{name}.obj")
    with open(obj_path, "wb") as f:
        f.write(obj)
    if not source_name:
        try:
            source_name = os.path.relpath(swf_path, ROOT)
        except ValueError:
            # Temporary probes and drag-and-drop SWFs can live on a different
            # Windows drive. Keep the input usable without a relative path.
            source_name = os.path.abspath(swf_path)
    manifest = {
        "optimized": optimize,
        "compactImports": compact_tm is not None,
        "numericConversions": NUMERIC_CONVERSIONS,
        "referenceConversions": REFERENCE_CONVERSIONS,
        "memberNamespaces": MEMBER_NAMESPACES,
        "lexicalCalls": LEXICAL_CALLS,
        "integerProducts": INTEGER_PRODUCTS,
        "propertyWrites": PROPERTY_WRITES,
        "abcStringPool": 1,
        "schema": "bvn-aot/1",
        "id": name,
        "swf": os.fspath(source_name).replace("\\", "/"),
        "swf_sha256": sha,
        "prefix": prefix,
        "abcIndex": abc_index,
        "obj": os.path.basename(obj_path),
        "obj_sha256": hashlib.sha256(obj).hexdigest(),
        "numericSlotTypes": numeric_types,
        "slotTypes": slot_types,
        "classes": classes,
        "scripts": scripts,
        "methods_total": total,
        "methods_compiled": successful,
        "methods_failed": failed,
        "seconds": round(time.time() - t0, 2),
    }
    if slot_reads:
        manifest["slotReads"] = slot_reads
    if rejected:
        # methods_compiled counts native entry points for the existing loader.
        # The rejected bodies never enter code generation.
        manifest.update(methods_accepted=successful-len(rejected), methods_rejected=len(rejected),
                        method_verification_errors=rejected)
    with open(os.path.join(out_dir, f"{name}.json"), "w", encoding="utf-8") as f:
        json.dump(manifest, f, ensure_ascii=False, indent=1, allow_nan=False)
    if verbose:
        print(f"AOT {name}: methods {manifest['methods_compiled']}/{manifest['methods_total']} "
              f"classes {len(classes)} obj {len(obj)}B in {manifest['seconds']}s -> {obj_path}")
    return manifest


def main():
    out = os.path.join(ROOT, "data", "aot")
    if len(sys.argv) >= 3 and sys.argv[1].startswith("--swf="):
        swf = sys.argv[1].split("=", 1)[1]
        name = sys.argv[2]
        out_dir = sys.argv[3] if len(sys.argv) > 3 else out
        build(swf, out_dir, id_hint=name)
        return
    names = sys.argv[1:] or ["ichigo", "title", "select", "common_ui"]
    paths = {
        "ichigo": "reference/swf_output_344/extracted/swf_output/assets/fighter/ichigo.swf",
        "title": "reference/OpenBleachVsNaruto/swf_source/#FighterTester/swfs/title.swf",
        "select": "reference/OpenBleachVsNaruto/swf_source/#FighterTester/swfs/select.swf",
        "common_ui": "reference/OpenBleachVsNaruto/swf_source/#FighterTester/swfs/common_ui.swf",
    }
    for n in names:
        build(paths.get(n, n), out, id_hint=n)


if __name__ == "__main__":
    main()
