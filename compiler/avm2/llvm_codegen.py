"""Compile AVM2 method bodies to LLVM IR for both AOT and JIT callers.

The native player supplies the bvnrt_* bindings. Python verification uses
As3Runtime. Both pass boxed i64 values and preserve the lexical scope:
    i64 fn(i64 self, i64 scope, i32 argc, i64* argv)
"""

from __future__ import annotations

import os
import sys

import llvmlite.ir as ir


from compiler.avm2.abc_parser import AbcFile
from compiler.avm2.as3rt import BOX, WITH_BOX, T_INT, T_UINT, T_BOOL, T_STRING, T_OBJECT, T_CLASS, from_double
from compiler.avm2.member_names import member_names
from compiler.avm2.integer_products import IntegerProducts, base_hint
from compiler.avm2.opcodes import OPCODES
from compiler.avm2.aot_compat import FRAME_ERRORS
from compiler.avm2.abc_ir import Instruction, MethodIR, build_method_ir, decode_method

I64 = ir.IntType(64)
I32 = ir.IntType(32)
I8 = ir.IntType(8)
VOID = ir.VoidType()
PTR = I8.as_pointer()
PTRI = I64.as_pointer()  # argv 数组指针


class CodegenError(Exception):
    pass


class VerificationError(CodegenError):
    """An AVM2 verifier rejection. Compiler or decode failures do not qualify."""

    def __init__(self, error_id: int, pc: int, message: str = ""):
        self.error_id, self.pc = error_id, pc
        super().__init__(message or f"VerifyError #{error_id} at {pc}: {FRAME_ERRORS[error_id]}")


class StackUnderflowError(VerificationError):
    """AVM2 operand stack underflow, VerifyError #1024."""

    def __init__(self, pc: int, depth: int, required: int):
        self.depth, self.required = depth, required
        super().__init__(1024, pc, f"VerifyError #1024: operand stack underflow at {pc}: "
                                   f"need {required}, have {depth}")


class StackOverflowError(VerificationError):
    """AVM2 operand stack overflow, VerifyError #1023."""

    def __init__(self, pc: int, depth: int, limit: int):
        self.depth, self.limit = depth, limit
        super().__init__(1023, pc, f"VerifyError #1023 at {pc}: stack depth {depth} exceeds max_stack {limit}")


_MOPS = {"li8", "li16", "li32", "lf32", "lf64", "si8", "si16", "si32", "sf32", "sf64", "lf32x4", "sf32x4"}
_FLOAT_OPS = {"lf32x4", "sf32x4", "pushfloat", "pushfloat4", "convert_f", "convert_f4", "unplus"}
_CALL_OPS = {"callstatic", "callmethod", "callproperty", "callpropvoid", "callproplex", "call", "constructprop",
             "constructsuper", "construct", "applytype", "callsuper", "callsupervoid"}
_NAME_OPS = {"getproperty", "setproperty", "initproperty", "getdescendants", "deleteproperty",
             "findpropstrict", "findproperty", "callproperty", "callpropvoid", "callproplex",
             "constructprop", "getsuper", "setsuper", "callsuper", "callsupervoid"}
_NO_RESULT = {"si8", "si16", "si32", "sf32", "sf64", "sf32x4", "bkptline", "nop", "bkpt", "label", "debug", "debugline", "debugfile", "timestamp", "jump",
              "lookupswitch", "throw", "returnvoid", "returnvalue", "pushwith", "pushscope",
              "popscope", "kill", "pop", "dxns", "dxnslate", "inclocal", "inclocal_i",
              "declocal", "declocal_i", "initproperty", "constructsuper", "callpropvoid", "callsupervoid"}


_NUMERIC_LOCALS = {"inclocal", "inclocal_i", "declocal", "declocal_i"}
_NUMERIC_UNARY = {"convert_i", "coerce_i", "convert_u", "coerce_u", "convert_d", "coerce_d",
                  "bitnot", "negate", "negate_i", "increment", "increment_i", "decrement", "decrement_i"}
_COMPARE_BRANCHES = {"ifeq", "ifne", "iflt", "ifle", "ifgt", "ifge",
                     "ifnlt", "ifnle", "ifngt", "ifnge"}
_NUMERIC_BINARY = _COMPARE_BRANCHES | {
    "add", "subtract", "multiply", "divide", "modulo", "bitand", "bitor", "bitxor",
    "lshift", "rshift", "urshift", "equals", "lessthan", "greaterthan", "lessequals",
    "greaterequals", "add_i", "subtract_i", "multiply_i",
}
_NUMERIC_TYPES = {"int", "uint", "Number"}


def _can_convert_object(b, value):
    # Only a boxed object, function, array or class can call back into AS3.
    # Use one unsigned range test and keep the exception query off the
    # primitive arithmetic path, including unboxed doubles and NaN.
    tag = b.and_(value, ir.Constant(I64, 0xffff00000000000f))
    index = b.sub(tag, ir.Constant(I64, BOX | T_OBJECT))
    return b.icmp_unsigned("<=", index, ir.Constant(I64, T_CLASS - T_OBJECT))


def _numeric_mask(mn_name, ins, return_kind, hints):
    name = ins.name
    if name in _NUMERIC_BINARY:
        return hints.get(ins.offset, 3)
    if name in _NUMERIC_LOCALS:
        return 1
    if (name in _NUMERIC_UNARY or (name == "coerce" and mn_name(ins.operands[0]) in _NUMERIC_TYPES)
            or (name == "returnvalue" and return_kind in _NUMERIC_TYPES)):
        return hints.get(ins.offset, 1)
    return 0


def _numeric_guard(b, mn_name, ins, peek, locals_buf, return_kind, hints):
    mask = _numeric_mask(mn_name, ins, return_kind, hints)
    if not mask:
        return None
    if ins.name in _NUMERIC_LOCALS:
        ptr = b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, ins.operands[0])])
        return _can_convert_object(b, b.load(ptr))
    if mask == 3:
        return b.or_(_can_convert_object(b, peek()), _can_convert_object(b, peek(1)))
    return _can_convert_object(b, peek(0 if mask == 1 else 1))


class _CallTraits:
    """Method signatures visible to a verifier in this DoABC only.

    Untyped receivers, ambiguous namespace sets and Function calls must
    take the ordinary dynamic path, including its argument order.
    """
    def __init__(self, abc):
        self.abc = abc
        self.owners = {}
        self.traits = {}
        self.parents = {}
        for ix, inst in enumerate(abc.instances):
            if inst is None or ix >= len(abc.classes):
                continue
            owner = abc.mn_qname(inst.name)
            if not owner:
                continue
            self.parents[owner] = abc.mn_qname(inst.super_name)
            for static, info in ((False, inst), (True, abc.classes[ix])):
                if info is None:
                    continue
                key = ("receiver", owner, static)
                self.owners[info.init_method] = key
                for trait in info.traits:
                    if trait.kind in (1, 2, 3):
                        self.owners[trait.method_index] = key
                    name = abc.mn_name(trait.name)
                    self.traits.setdefault((owner, static, name), []).append(trait)

    def captured_integers(self, index):
        # A newfunction can share its body with multiple lexical parents.
        # Only a unique creation site with a visible typed activation is
        # evidence of a non-dynamic captured int/uint operand.
        if not hasattr(self, "_captures"):
            self._captures = {}
            for parent in self.abc.method_bodies:
                if b"\x40" not in parent.code:
                    continue
                code = decode_method(parent.code)
                safe = not any(i.name in ("pushwith", "newcatch", "popscope") for i in code)
                names = {self.abc.mn_qname(t.name) for t in parent.traits if t.kind in (0, 6)
                         and self.abc.mn_qname(t.type_name) in ("int", "uint")}
                activation = False
                for i in code:
                    if i.name == "newactivation":
                        activation = True
                    if i.name == "newfunction":
                        child = i.operands[0]
                        if safe and activation and child not in self._captures:
                            self._captures[child] = names
                        else:
                            self._captures[child] = set()
        return self._captures.get(index, ())

    def early_arguments(self, direct, ins):
        # The code generator and cache reader must make the same decision.
        call = direct.get(ins.offset)
        if not call:
            return []
        receiver, arguments = call
        plan = []
        formals = self.formal_types(receiver, *ins.operands)
        for i, (hint, type_id) in enumerate(zip(arguments, formals)):
            kind = self.abc.mn_qname(type_id)
            reference = type_id and kind not in (*MethodCompiler._scalar_types, "", "*", "void")
            if reference or ((kind in _NUMERIC_TYPES or kind == "String")
                             and hint not in ("primitive", "integer", "text")):
                plan.append((i, type_id, kind))
        return plan[::-1] if len(plan)>1 else []

    def formal_types(self, receiver, name_idx, argc):
        candidates = self.members(receiver, name_idx)
        if len(candidates) != 1 or candidates[0].kind != 1:
            return ()
        signature = self.abc.methods[candidates[0].method_index]
        n = signature.param_count
        if argc < n-len(signature.options) or (argc > n and not signature.flags & 0x15):
            return ()
        return signature.param_types[:argc]

    def members(self, receiver, name_idx):
        abc = self.abc
        if not isinstance(receiver, tuple) or receiver[0] != "receiver":
            return ()
        _, owner, static = receiver
        mn = abc.mn_at(name_idx)
        if mn.get("kind") == 7:
            scopes = (mn.get("ns"),)
        elif mn.get("kind") == 9:
            scopes = abc.ns_sets[mn["ns_set"]]
        else:
            return ()
        name = abc.mn_name(name_idx)
        seen = set()
        while owner and owner not in seen:
            seen.add(owner)
            members = self.traits.get((owner, static, name), ())
            candidates = [t for t in members if abc.mn_at(t.name).get("ns") in scopes]
            if candidates:
                return candidates
            if static:
                return ()
            owner = self.parents.get(owner)
        return ()


class _OperandHints:
    """Non-null String results choose the string hint for the left operand
    of add. Ordinary String parameters and member reads can still be null.
    A guard mask has one bit for each operand that might call user code,
    starting with the top of the stack at bit zero. Values pushed in a
    block and locals assigned once at method entry can prove a primitive.
    At joins stack values conservatively become unknown.
    """
    def __init__(self, abc, blocks, params, owner=None, products=None):
        self.products = products
        self.abc = abc
        self.direct = {}
        self.right_strings = set()
        self.integer_membership = set()
        self.integer_operands = {}
        self.guards = {}
        self.fixed = {}
        self.entry_writes = set()
        other_writes = set()
        for block, part in blocks.items():
            for ins in part.instrs:
                if ins.name.startswith("setlocal"):
                    idx = self.local(ins)
                    if block == 0 and idx not in self.entry_writes:
                        self.entry_writes.add(idx)
                    else:
                        other_writes.add(idx)
                elif ins.name in _NUMERIC_LOCALS or ins.name == "kill":
                    other_writes.add(ins.operands[0])
                elif ins.name == "hasnext2":
                    other_writes.update(ins.operands)
        self.entry_writes.difference_update(other_writes)
        if owner and 0 not in other_writes and 0 not in self.entry_writes:
            self.fixed[0] = owner
        for idx, type_id in enumerate(params, 1):
            if idx not in other_writes and idx not in self.entry_writes:
                kind = abc.mn_qname(type_id)
                if kind in _NUMERIC_TYPES or kind in ("String", "Boolean"):
                    self.fixed[idx] = "integer" if kind in ("int", "uint") else "primitive"
                elif type_id and kind not in ("", "*", "Object"):
                    receiver = ("receiver", kind, False)
                    self.fixed[idx] = products.typed(receiver, type_id) if products else receiver
        self.entry_writes.difference_update(range(len(params) + 1))

    @staticmethod
    def local(ins):
        return ins.operands[0] if ins.operands else int(ins.name[-1])

    def start(self, depth, scope=0):
        self.stack = [None] * depth
        if self.products:
            self.products.start(scope)
        if self.products and self.products.protected:
            # A handler can be reached before an entry assignment.
            # Do not carry SSA values into a non-dominated block.
            self.fixed = {i: base_hint(h) for i, h in self.fixed.items()}

    def visit(self, ins, consumed, produced):
        name = ins.name
        args = self.stack[-consumed:] if consumed else []
        if consumed:
            del self.stack[-consumed:]
        if name == "dup":
            self.stack.extend(args * 2)
            return
        if name == "swap":
            self.stack.extend(reversed(args))
            return
        sources = args
        if self.products:
            args = [base_hint(v) for v in sources]
        if name in _NUMERIC_BINARY or name in _NUMERIC_UNARY or name in ("coerce", "returnvalue"):
            mask = 0
            for value in args:
                mask = (mask << 1) | (value not in ("text", "primitive", "integer"))
            self.guards[ins.offset] = mask
            integers = 0
            for value in args:
                integers = (integers << 1) | (value == "integer")
            if integers:
                self.integer_operands[ins.offset] = integers
        # AIR specializes in on int/uint expressions. Coercing to * or
        # Number loses that specialization even for the same numeric value.
        if name in ("callproperty", "callpropvoid") and ins.operands[1] > 1 and args:
            if isinstance(args[0], tuple) and len(args)==ins.operands[1]+1:
                self.direct[ins.offset] = (args[0], args[1:])
        if name == "in" and args[0] in ("integer", "integer_call"):
            self.integer_membership.add(ins.offset)
        hint = None
        if name == "pushstring" or name == "convert_s":
            hint = "text"
        elif name == "add":
            if args[1] == "text":
                self.right_strings.add(ins.offset)
            hint = "text" if "text" in args else "primitive"
        elif name == "getlex":
            hint = ("receiver", self.abc.mn_qname(ins.operands[0]), True)
        elif name == "coerce" and ins.operands[0]:
            hint = ("receiver", self.abc.mn_qname(ins.operands[0]), False)
        elif name == "coerce_s" and args[0] == "text":
            hint = "text"
        elif name in ("findpropstrict", "findproperty") and self.abc.mn_qname(ins.operands[0]) == "String":
            hint = "builtin"
        elif (name in ("callproperty", "constructprop") and len(args) == 2 and args[0] == "builtin"
              and self.abc.mn_qname(ins.operands[0]) == "String"):
            hint = "text"
        elif name in ("findpropstrict", "findproperty") and self.abc.mn_qname(ins.operands[0]) in ("int", "uint"):
            hint = "integer_ctor"
        elif (name in ("callproperty", "constructprop") and len(args) == 2 and args[0] == "integer_ctor"
              and self.abc.mn_qname(ins.operands[0]) in ("int", "uint")):
            # Keep generic numeric conversion guards on function results.
            hint = "integer_call"
        elif name in ("pushbyte", "pushshort", "pushint", "pushuint", "convert_i", "convert_u",
                      "coerce_i", "coerce_u", "bitnot", "negate_i", "increment_i", "decrement_i",
                      "add_i", "subtract_i", "multiply_i", "bitand", "bitor", "bitxor", "lshift", "rshift", "urshift"):
            hint = "integer"
        elif name.startswith("setlocal"):
            idx = self.local(ins)
            if idx in self.entry_writes:
                self.fixed[idx] = sources[0]
        elif name.startswith("getlocal"):
            hint = self.fixed.get(self.local(ins))
        elif (name in _NUMERIC_UNARY or name in _NUMERIC_BINARY or name in {
                "pushbyte", "pushshort", "pushint", "pushuint", "pushdouble", "pushnan", "pushnull",
                "pushundefined", "pushtrue", "pushfalse", "coerce_s", "convert_b", "coerce_b",
                "strictequals", "not", "typeof", "istype", "istypelate", "instanceof", "in"}):
            hint = "primitive"
        if self.products:
            hint = self.products.visit(ins, sources, hint)
        if produced:
            self.stack.append(hint)


# Non-throwing bytecodes in avmplus/core/opcodes.tbl. Keep pushwith
# exceptional because this backend emits a null check at that instruction.
_NO_THROW = {
    "bkpt", "nop", "kill", "label", "jump", "iftrue", "iffalse", "ifstricteq", "ifstrictne",
    "lookupswitch", "popscope", "pushnull", "pushundefined", "pushfloat", "pushbyte",
    "pushshort", "pushtrue", "pushfalse", "pushnan", "pop", "dup", "swap", "pushstring",
    "pushint", "pushuint", "pushdouble", "pushscope", "pushnamespace", "returnvoid", "sxi1",
    "sxi8", "sxi16", "pushfloat4", "getlocal", "setlocal", "getglobalscope", "getscopeobject",
    "getouterscope", "getglobalslot", "setglobalslot", "typeof", "not", "getlocal0", "getlocal1",
    "getlocal2", "getlocal3", "setlocal0", "setlocal1", "setlocal2", "setlocal3", "bkptline", "timestamp",
}


def _live_blocks(body, blocks):
    for e in body.exceptions:
        if not 0 <= e["from"] <= e["to"] <= e["target"] < len(body.code):
            raise VerificationError(1054, 0)
    if not body.code:
        raise VerificationError(1020, 0)
    # AVM2 checks code reachable from entry, including handlers of
    # instructions that can actually throw. A loop header also polls
    # for interrupts, creating an exceptional edge at the back target.
    todo = [0]
    live, handlers, forward, back = set(), set(), set(), {}
    while todo:
        start = todo.pop()
        if start in live:
            continue
        block = blocks[start]
        live.add(start)
        last = block.instrs[-1]
        spec = OPCODES.get(last.opcode)
        if spec and (len(last.operands) < spec[1] or
                     (last.name == "lookupswitch" and len(last.targets) != last.operands[1] + 2)):
            raise CodegenError(f"incomplete {last.name} at {last.offset}")
        for target in last.targets:
            if not 0 <= target < len(body.code):
                raise VerificationError(1021, last.offset)
            if target not in blocks:
                # A target inside a linearly decoded operand can be a
                # separate instruction stream. No proven AVM2 error here.
                raise CodegenError(f"invalid branch target {target} for linear decoding")
            if target <= last.offset:
                back[target] = last.offset
            else:
                forward.add(target)
        todo.extend(block.succ)
        for e in body.exceptions:
            target, lo, hi = e["target"], e["from"], e["to"]
            if target in handlers:
                continue
            if (any(lo <= ins.offset < hi and ins.name not in _NO_THROW for ins in block.instrs)
                    or any(lo <= t < hi and t <= last.offset for t in last.targets)):
                if target not in blocks:
                    raise CodegenError(f"invalid handler target {target} for linear decoding")
                handlers.add(target)
                todo.append(target)
    for target, pc in back.items():
        if target not in forward and target not in handlers and body.code[target] != 0x09:  # label
            raise VerificationError(1021, pc)
    return {s: block for s, block in blocks.items() if s in live}, handlers


def verify_stack(abc, body, blocks, hints=None, handlers=None):
    """Verify local registers, operand and local scope stacks before lowering."""
    mi = abc.methods[body.method_index]
    scope_limit = body.max_scope_depth - body.init_scope_depth
    if body.local_count <= mi.param_count or scope_limit < 0:
        raise VerificationError(1107, 0)
    if mi.flags & 5 and body.local_count <= mi.param_count + 1:  # arguments or rest
        raise VerificationError(1025, 0)
    if handlers is None:
        blocks, handlers = _live_blocks(body, blocks)
    # Handlers start with only the exception atom. The inherited scope
    # prefix is restored at runtime and never counts as a local scope.
    todo = [(target, 1, 0) for target in handlers] + [(0, 0, 0)]
    entries = {}
    while todo:
        start, depth, scope = todo.pop()
        if start in entries:
            prev_depth, prev_scope = entries[start]
            if depth != prev_depth:
                raise VerificationError(1030, start)
            if scope != prev_scope:
                raise VerificationError(1031, start)
            continue
        entries[start] = depth, scope
        if hints:
            hints.start(depth, scope)
        if depth > body.max_stack:
            raise StackOverflowError(start, depth, body.max_stack)
        block = blocks[start]
        for ins in block.instrs:
            name, args = ins.name, ins.operands
            spec = OPCODES.get(ins.opcode)
            if not spec or not spec[0] or spec[1] < 0:
                raise VerificationError(1011, ins.offset)
            if name in _FLOAT_OPS:
                if (abc.major, abc.minor) < (47, 16):
                    raise VerificationError(1011, ins.offset)
                if name in ("pushfloat", "pushfloat4"):
                    pool = abc.floats if name == "pushfloat" else abc.float4s
                    if not 0 < args[0] < len(pool):
                        raise VerificationError(1032, ins.offset)
            if name == "getouterscope" and args[0] >= body.init_scope_depth:
                raise VerificationError(1019, ins.offset)
            if name == "callstatic" and args[0] >= len(abc.methods):
                raise VerificationError(1107, ins.offset)
            # The table gives the static delta. Additional arguments, literal
            # entries and runtime namespaces/names are consumed separately.
            delta = spec[2]
            if name in _CALL_OPS or name == "newarray":
                delta -= args[-1]
            elif name == "newobject":
                delta -= 2 * args[0]
            if name in _NAME_OPS:
                kind = abc.mn_at(args[0])["kind"]
                delta -= 2 if kind in (0x11, 0x12) else int(kind in (0x0f, 0x10, 0x1b, 0x1c))
            # After consuming its inputs, an instruction leaves zero or
            # one result. dup and swap leave two, even at minimum depth.
            produces = 2 if name in ("dup", "swap") else int(
                name not in _NO_RESULT and not name.startswith(("if", "set")))
            depth += delta
            if depth < produces:
                raise StackUnderflowError(ins.offset, depth - delta, produces - delta)
            if depth > body.max_stack:
                raise StackOverflowError(ins.offset, depth, body.max_stack)
            if name == "callmethod":
                # AVMPlus rejects early binding by dispatch id in external ABC.
                raise VerificationError(1051 if args[0] else 1072, ins.offset)
            if 0xd0 <= ins.opcode <= 0xd7:
                if (ins.opcode & 3) >= body.local_count:
                    raise VerificationError(1025, ins.offset)
            elif name in _NUMERIC_LOCALS or name in ("getlocal", "setlocal", "kill", "hasnext2"):
                if max(args) >= body.local_count:
                    raise VerificationError(1025, ins.offset)
                if name == "hasnext2" and args[0] == args[1]:
                    raise VerificationError(1124, ins.offset)
            elif name in ("pushscope", "pushwith"):
                scope += 1
                if scope > scope_limit:
                    raise VerificationError(1017, ins.offset)
            elif name == "popscope":
                scope -= 1
                if scope < 0:
                    raise VerificationError(1018, ins.offset)
            elif name == "getscopeobject" and args[0] >= scope:
                raise VerificationError(1019, ins.offset)
            elif ((name == "newcatch" and args[0] >= len(body.exceptions)) or
                  (name == "newactivation" and not mi.flags & 2)):
                raise VerificationError(1113, ins.offset)
            if hints:
                hints.visit(ins, produces - delta, produces)
        if not block.terminal and block.end == len(body.code):
            raise VerificationError(1020, block.instrs[-1].offset)
        todo.extend((target, depth, scope) for target in block.succ)


def _verified_method(abc, body, params, owner=None, calls=None):
    ir_method = build_method_ir(abc, body)
    if ir_method.errors:
        raise CodegenError("; ".join(ir_method.errors))
    ir_method.blocks, handlers = _live_blocks(body, ir_method.blocks)
    products = None
    if calls and any(i.name == "multiply" for i in ir_method.instructions):
        lexical = not any(i.name == "pushwith" for i in ir_method.instructions)
        products = IntegerProducts(abc, calls, body, bool(handlers), owner, lexical)
    hints = _OperandHints(abc, ir_method.blocks, params, owner, products)
    verify_stack(abc, body, ir_method.blocks, hints, handlers)
    return ir_method, hints


def needs_integer_products(abc):
    """Scan for live integer product conversions with the code generator's proofs."""
    calls = None
    for body in abc.method_bodies:
        if b"\xa2" not in body.code:  # multiply. An immediate can be a false positive.
            continue
        if calls is None:
            calls = _CallTraits(abc)
        mi = abc.methods[body.method_index]
        _, hints = _verified_method(abc, body, mi.param_types, calls.owners.get(body.method_index), calls)
        if hints.products and hints.products.consumers:
            return True
    return False


def needs_numeric_conversions(abc):
    """Test the same entry and operand proofs as code generation, without emitting IR."""
    for body in abc.method_bodies:
        mi = abc.methods[body.method_index]
        for type_id in mi.param_types:
            kind = abc.mn_qname(type_id)
            if kind in _NUMERIC_TYPES or kind == "String":
                return True
        method, hints = _verified_method(abc, body, mi.param_types)
        result = abc.mn_qname(mi.return_type) if body.exceptions else None
        for block in method.blocks.values():
            for ins in block.instrs:
                # A right-hand String hint only matters when bit 1 is set
                # for the left operand of add, already covered by this mask.
                if _numeric_mask(abc.mn_qname, ins, result, hints.guards):
                    return True
    return False


# ---- 运行时符号 --------------------------------------------------------------

def needs_property_writes(abc):
    """Legacy literal setproperty shared a helper with initproperty."""
    for body in abc.method_bodies:
        if 0x61 not in body.code:
            continue
        method = abc.methods[body.method_index]
        ir_method, _ = _verified_method(abc, body, method.param_types)
        for block in ir_method.blocks.values():
            for ins in block.instrs:
                if (ins.name == "setproperty" and abc.mn_at(ins.operands[0]).get("kind", 7)
                        not in (0x0F, 0x10, 0x11, 0x12, 0x1B, 0x1C)):
                    return True
    return False


def needs_lexical_calls(abc):
    """Whether old machine code missed activation or argument semantics."""
    calls = _CallTraits(abc)
    for body in abc.method_bodies:
        method = abc.methods[body.method_index]
        if method.flags & 1 and any(t and abc.mn_qname(t) not in (*MethodCompiler._scalar_types, "", "*", "void")
                                    for t in method.param_types):
            return True
        if any(t.kind in (0, 6) and t.slot_id and t.type_name for t in body.traits):
            return True
        # Validate legacy method frames as part of the same one-time scan.
        # A dead instruction cannot change the object; a malformed live
        # frame must go through normal strict/deferred compilation.
        ir_method, hints = _verified_method(abc, body, method.param_types, calls.owners.get(body.method_index))
        for block in ir_method.blocks.values():
            for ins in block.instrs:
                if (ins.name == "getproperty" and
                        abc.mn_at(ins.operands[0]).get("kind") in (0x0d, 0x10, 0x12, 0x1c)):
                    return True
                if ins.name in ("callproplex", "getdescendants") or (
                        ins.offset in hints.direct and calls.early_arguments(hints.direct, ins)):
                    return True
    return False


def needs_reference_conversions(abc):
    """Could a pre-type-check object run different code from this compiler?"""
    def typed(idx):
        return idx and abc.mn_qname(idx) not in (*MethodCompiler._scalar_types, "", "*", "void")

    for body in abc.method_bodies:
        method = abc.methods[body.method_index]
        if typed(method.return_type) or any(typed(idx) for idx in method.param_types):
            return True
        # Old code selected the shortest protected range first. A change
        # of table order is observable only for overlapping handlers.
        for i, a in enumerate(body.exceptions):
            for b in body.exceptions[i+1:]:
                if (a["from"] < b["to"] and b["from"] < a["to"] and
                        a["to"]-a["from"] > b["to"]-b["from"]):
                    return True
        for ins in decode_method(body.code):
            if ins.name in {"convert_o", "instanceof", "istype", "astype", "pushwith",
                            "getsuper", "setsuper", "callsuper", "callsupervoid"}:
                return True
            if ins.name == "coerce" and typed(ins.operands[0]):
                return True
    return False


# ---- 方法编译器 --------------------------------------------------------------

class MethodCompiler:
    def __init__(self, abc: AbcFile, rt, abc_index: int, module: ir.Module, prefix: str,
                 *, method_base: int = 0, class_base: int = 0):
        self.abc = abc
        self.rt = rt
        self.abc_index = abc_index
        self.module = module
        self.prefix = prefix
        # One SWF can carry several independent DoABC pools. Only exported
        # method symbols and class handles need SWF-wide numbering.
        self.method_base = method_base
        self.class_base = class_base
        self.compiled: dict[int, ir.Function] = {}
        self.strings: dict[str, ir.GlobalVariable] = {}
        self.cstr_cache: dict[str, ir.GlobalVariable] = {}
        self._method_class: dict[int, str] | None = None
        self._script_layouts = None
        self._bodies = {b.method_index:b for b in abc.method_bodies if b is not None}
        self.lexicals = None
        # A Multiname may include the package that exports a namespace
        # constant. Retain its QName for a final lookup after local scopes.
        self._namespace_exports = {}
        self._class_exports = set()
        for script in abc.scripts:
            for tr in script.traits:
                if tr.kind in (0, 6) and tr.vkind == 8:
                    self._namespace_exports.setdefault(abc.mn_name(tr.name), []).append(tr.name)
                if tr.kind == 4:
                    self._class_exports.add(abc.mn_qname(tr.name))
        # A public Multiname with only one explicit package has the same
        # lookup as its QName. Preserve that package for class references:
        # embedded source libraries often repeat short timeline names.
        self.block_index = 0
        self._exported_slots = {}
        for script in abc.scripts:
            for tr in script.traits:
                if tr.kind in (0, 1, 5, 6):
                    self._exported_slots.setdefault(abc.mn_name(tr.name), []).append(tr.name)
        self._class_names = {}
        self._member_names = member_names(abc)
        self._call_traits = _CallTraits(abc)
        if self._class_exports:
            for idx, mn in enumerate(abc.multinames):
                if not mn or mn.get("kind") != 0x09 or not mn.get("ns_set"):
                    continue
                allowed = abc.ns_sets[mn["ns_set"]]
                if len(allowed) != 1:
                    continue
                kind, key = abc.namespaces[allowed[0]]
                if kind == 0x16 and abc.str_at(key):
                    qualified = abc.str_at(key) + ":" + abc.mn_name(idx)
                    if qualified in self._class_exports:
                        self._class_names[idx] = qualified

    def _script_slots(self, method_index: int):
        # Slot 1 of getglobalscope refers to the defining ABC script. Other
        # scripts in the same domain may reuse that number for different
        # public classes. Link the slot to its QName at compile time.
        if self._script_layouts is None:
            layouts = {}
            def bind(method, slots):
                if method >= 0:
                    if method in layouts and layouts[method] != slots:
                        layouts[method] = {}
                    else:
                        layouts[method] = slots
            for script in self.abc.scripts:
                slots = {t.slot_id: self.abc.mn_qname(t.name) for t in script.traits
                         if t.kind in (0, 4, 5, 6) and t.slot_id > 0}
                bind(script.init_method, slots)
                for trait in script.traits:
                    if trait.kind in (1, 2, 3, 5):
                        bind(trait.method_index, slots)
                    if trait.kind != 4:
                        continue
                    for group in (self.abc.instances, self.abc.classes):
                        i = trait.class_index
                        if 0 <= i < len(group) and group[i]:
                            bind(group[i].init_method, slots)
                            for t in group[i].traits:
                                if t.kind in (1, 2, 3, 5):
                                    bind(t.method_index, slots)
            self._script_layouts = layouts
        if method_index not in self._script_layouts:
            # A nested function captures the script of its creator. Resolve
            # owners lazily, once per ABC, only when such a function needs it.
            if not hasattr(self, "_closure_owners"):
                owners = {}
                for mid, body in self._bodies.items():
                    if 0x40 not in body.code:  # newfunction
                        continue
                    try:
                        ops = decode_method(body.code)
                    except (ValueError, IndexError):
                        continue
                    for op in ops:
                        if op.name == "newfunction":
                            owners.setdefault(op.operands[0], set()).add(mid)
                self._closure_owners = owners
            pending, seen, parents = [method_index], set(), []
            while pending:
                mid = pending.pop()
                if mid in seen:
                    continue
                seen.add(mid)
                if mid in self._script_layouts:
                    parents.append(self._script_layouts[mid])
                else:
                    pending.extend(self._closure_owners.get(mid, ()))
            if parents and all(x == parents[0] for x in parents):
                self._script_layouts[method_index] = parents[0]
        return self._script_layouts.get(method_index, {})

    def _declaring_class(self, method_index: int) -> str:
        """方法所属的类（实例 traits 的 method -> 类名；构造器 init_method -> 类名）。"""
        if self._method_class is None:
            m: dict[int, str] = {}
            for ci, inst in enumerate(self.abc.instances):
                if inst is None:
                    continue
                qn = self.abc.mn_qname(inst.name)
                if inst.init_method not in m:
                    m[inst.init_method] = qn
                for tr in inst.traits:
                    if tr.kind in (1,2,3) and tr.method_index not in m:
                        m[tr.method_index] = qn
                cl = self.abc.classes[ci] if ci < len(self.abc.classes) else None
                if cl:
                    if cl.init_method not in m:
                        m[cl.init_method] = qn
                    for tr in cl.traits:
                        if tr.kind in (1,2,3) and tr.method_index not in m:
                            m[tr.method_index] = qn
            self._method_class = m
        return self._method_class.get(method_index, "")

    # ---- 外部函数声明 ----
    @staticmethod
    def _scope_marker(b, value, prefix):
        high = b.and_(value, ir.Constant(I64, 0xFFFF000000000000))
        selected = b.icmp_unsigned("==", high, ir.Constant(I64, prefix))
        return b.select(selected, b.xor(value, ir.Constant(I64, BOX ^ WITH_BOX)), value)

    def fn(self, name: str, ret, args) -> ir.Function:
        # 运行库符号通过 llvm.add_symbol 注册（As3Runtime.install），这里只声明。
        existing = self.module.globals.get(name)
        if existing is not None:
            return existing
        return ir.Function(self.module, ir.FunctionType(ret, args), name=name)

    def cstr_i8(self, b: ir.IRBuilder, s: str) -> ir.Value:
        """返回 i8* 指向的全局常量字符串地址。"""
        g = self.cstr(s)
        return b.bitcast(g, PTR)

    def string_atom(self, b: ir.IRBuilder, value: str) -> ir.Value:
        ptr = self.cstr_i8(b, value)
        if "\0" in value:
            # ABC strings carry their byte length. A C string loses suffixes
            # after U+0000, including UTF payloads and embedded separators.
            width = ir.Constant(I32, len(value.encode("utf-8")))
            return b.call(self.fn("bvnrt_push_string_bytes", I64, [PTR, I32]), [ptr, width])
        return b.call(self.fn("bvnrt_push_string", I64, [PTR]), [ptr])

    def cstr(self, s: str) -> ir.Value:
        if s in self.cstr_cache:
            return self.cstr_cache[s]
        data = s.encode("utf-8") + b"\x00"
        ty = ir.ArrayType(I8, len(data))
        g = ir.GlobalVariable(self.module, ty, name=f"str_{self.prefix}{len(self.cstr_cache)}")
        g.global_constant = True
        g.linkage = "private"
        g.initializer = ir.Constant(ty, list(data))
        self.cstr_cache[s] = g
        return g

    # ---- 工具 ----
    def mn_name(self, idx: int) -> str:
        if idx in self._member_names:
            return self._member_names[idx]
        if idx in self._class_names:
            return self._class_names[idx]
        return self.abc.mn_qname(idx)

    _scalar_types = ("int", "uint", "Number", "Boolean", "String", "Object")

    @staticmethod
    def _int_atom(b, raw, unsigned=False):
        # Box the low 32 bits exactly as pack(1|2, uint32_t(value)).
        # In particular, sign extension must not overwrite the tag bits.
        tag = T_UINT if unsigned else T_INT
        if isinstance(raw, int):
            return ir.Constant(I64, BOX | tag | ((raw & 0xffffffff) << 4))
        return b.or_(b.shl(b.zext(raw, I64), ir.Constant(I64, 4)), ir.Constant(I64, BOX | tag))

    @staticmethod
    def _int_payload(b, atom):
        return b.trunc(b.lshr(atom, ir.Constant(I64, 4)), I32)

    @staticmethod
    def _integer_check(b, atom):
        tag = b.and_(atom, ir.Constant(I64, 0xffff00000000000f))
        index = b.sub(tag, ir.Constant(I64, BOX | T_INT))
        return b.icmp_unsigned("<=", index, ir.Constant(I64, T_UINT - T_INT))

    @staticmethod
    def _guarded_atom(b, fast, condition, slow):
        if condition is None:
            return fast
        original = b.block
        with b.if_then(b.not_(condition), likely=False):
            other = slow()
            converted = b.block
        result = b.phi(I64)
        result.add_incoming(fast, original)
        result.add_incoming(other, converted)
        return result

    def _int_conversion(self, b, value, unsigned, known=False):
        def slow():
            if unsigned:
                raw = b.call(self.fn("bvnrt_to_int", I32, [I64]), [value])
                return self._int_atom(b, raw, True)
            return b.call(self.fn("bvnrt_convert_int", I64, [I64]), [value])
        if not known and not self._integer_kernel:
            return slow()
        result = self._int_atom(b, self._int_payload(b, value), unsigned)
        return self._guarded_atom(b, result, None if known else self._integer_check(b, value), slow)

    def _bit_operation(self, b, ins, left, right):
        # Keep the ordinary helper as the slow path for String, Number and
        # objects. It implements ToPrimitive, left-to-right, with exceptions.
        name = ins.name
        fn, op = {"bitand": ("bvnrt_op_band", b.and_), "bitor": ("bvnrt_op_bor", b.or_),
                  "bitxor": ("bvnrt_op_bxor", b.xor), "lshift": ("bvnrt_op_shl", b.shl),
                  "rshift": ("bvnrt_op_shr", b.ashr), "urshift": ("bvnrt_op_ushr", b.lshr)}[name]
        def slow():
            return b.call(self.fn(fn, I64, [I64, I64]), [left, right])
        known = self._hints.integer_operands.get(ins.offset, 0)
        if known != 3 and not self._integer_kernel:
            return slow()
        cond = None
        if not known & 2:
            cond = self._integer_check(b, left)
        if not known & 1:
            test = self._integer_check(b, right)
            cond = test if cond is None else b.and_(cond, test)
        x = self._int_payload(b, left)
        y = self._int_payload(b, right)
        if name.endswith("shift"):
            # LLVM shifts by >= 32 are poison; AVM2 masks every count.
            y = b.and_(y, ir.Constant(I32, 31))
        result = self._int_atom(b, op(x, y), name == "urshift")
        return self._guarded_atom(b, result, cond, slow)

    @staticmethod
    def _widen_integer(b, value):
        # Old objects share op_add/sub/mul with *_i. Sending a Number for
        # one integer operand selects ordinary arithmetic with either VM.
        # Preserve strings and objects so + can still concatenate.
        key = b.and_(value, ir.Constant(I64, 0xffff00000000000f))
        signed = b.icmp_unsigned("==", key, ir.Constant(I64, BOX | T_INT))
        unsigned = b.icmp_unsigned("==", key, ir.Constant(I64, BOX | T_UINT))
        raw = b.trunc(b.lshr(value, ir.Constant(I64, 4)), I32)
        integer = b.select(signed, b.sext(raw, I64), b.zext(raw, I64))
        number = b.bitcast(b.sitofp(integer, ir.DoubleType()), I64)
        return b.select(b.or_(signed, unsigned), number, value)

    def _comparison(self, b, ins, helper, left, right):
        def slow():
            return b.call(self.fn(helper, I64, [I64, I64]), [left, right])

        if ins.offset not in self._loop_ops:
            return slow()
        # Normalize tagged int and uint independently. The full signed
        # and unsigned ranges are exactly representable in a double.
        # Strings, user valueOf, XML equality and mixed comparisons retain
        # the normal VM path, including its order and exception handling.
        x, y = (self._widen_integer(b, v) for v in (left, right))
        def number(v):
            prefix = b.lshr(v, ir.Constant(I64, 48))
            return b.icmp_unsigned("!=", prefix, ir.Constant(I64, BOX >> 48))
        numeric = b.and_(number(x), number(y))
        relation = {"equals": "==", "stricteq": "==", "ne": "!=", "strictne": "!=",
                    "lt": "<", "le": "<=", "gt": ">", "ge": ">="}[helper.removeprefix("bvnrt_op_")]
        # NaN compares unequal even to itself. Negated branch opcodes
        # invert their ordered predicate at the existing branch site.
        compare = b.fcmp_unordered if relation == "!=" else b.fcmp_ordered
        test = compare(relation, b.bitcast(x, ir.DoubleType()), b.bitcast(y, ir.DoubleType()))
        boolean = b.select(test, ir.Constant(I64, BOX | T_BOOL | 16), ir.Constant(I64, BOX | T_BOOL))
        return self._guarded_atom(b, boolean, numeric, slow)

    def _scalar_value(self, b, value, kind):
        if kind in ("Number", "Boolean"):
            op = "bvnrt_convert_double" if kind == "Number" else "bvnrt_convert_bool"
            if kind == "Boolean":
                # Preserve only the two canonical atoms. In particular, a
                # nonzero payload such as 2 must be normalized to true.
                key = b.and_(value, ir.Constant(I64, 0xffffffffffffffef))
                ready = b.icmp_unsigned("==", key, ir.Constant(I64, BOX | T_BOOL))
            else:
                # Reuse a Number including both zeros and infinities. NaNs
                # and boxed values still go through canonicalization in the VM.
                magnitude = b.and_(value, ir.Constant(I64, 0x7fffffffffffffff))
                ready = b.icmp_unsigned("<=", magnitude, ir.Constant(I64, 0x7ff0000000000000))
            return self._guarded_atom(b, value, ready,
                                      lambda: b.call(self.fn(op, I64, [I64]), [value]))
        if kind in ("String", "Object"):
            # Typed String coercion preserves null. Explicit String(value)
            # and convert_s stringify null and undefined instead.
            undef = b.call(self.fn("bvnrt_push_undefined", I64, []), [])
            null = b.call(self.fn("bvnrt_push_null", I64, []), [])
            missing = b.icmp_unsigned("==", value, undef)
            if kind == "String":
                missing = b.or_(missing, b.icmp_unsigned("==", value, null))
                key = b.and_(value, ir.Constant(I64, 0xffff00000000000f))
                ready = b.or_(missing, b.icmp_unsigned("==", key, ir.Constant(I64, BOX | T_STRING)))
                value = self._guarded_atom(b, value, ready,
                                           lambda: b.call(self.fn("bvnrt_convert_string", I64, [I64]), [value]))
            return b.select(missing, null, value)
        return self._int_conversion(b, value, kind == "uint")

    def _reference_name(self, idx: int, depth=0) -> str:
        # A TypeName operand is not interchangeable with the raw Vector
        # factory. Preserve each nested parameter through the native ABI.
        if not idx:
            return "*"
        if depth > 64:
            raise CodegenError("recursive or deeply nested type name")
        mn = self.abc.mn_at(idx)
        if mn.get("kind") != 0x1d:
            return self.mn_name(idx)
        args = mn.get("params", [])
        if len(args) != 1 or not mn.get("qname"):
            raise CodegenError("invalid generic type")
        return self.mn_name(mn["qname"]) + ".<" + self._reference_name(args[0], depth+1) + ">"

    def _reference_op(self, b, value, idx, mode=0):
        target = self.cstr_i8(b, self._reference_name(idx))
        op = self.fn("bvnrt_type_operation", I64, [I64, PTR, I32])
        return b.call(op, [value, target, ir.Constant(I32, mode)])

    def _is_reference(self, idx):
        return idx and self.mn_name(idx) not in (*self._scalar_types, "", "*", "void")

    def late_namespace(self, idx):
        # Private namespace identity includes both the ABC ordinal and the
        # namespace pool index, even for two empty URIs in the same movie.
        group = self.abc.mn_at(idx).get("ns_set", 0)
        if not 0 < group < len(self.abc.ns_sets):
            return ""
        names = []
        for entry in self.abc.ns_sets[group]:
            kind, value = self.abc.namespaces[entry]
            if kind == 5:
                names.append(f"\x05{self.prefix}#{self.block_index}:{entry}")
            elif kind not in (0x16, 8) or self.abc.str_at(value):
                names.append(chr(0x18 if kind == 0x1a else kind) + self.abc.str_at(value))
        return "\x1e".join(names)

    def lexical_name(self, idx: int) -> str:
        # Package variables are often defined in another DoABC. Qualify
        # single-package lexical lookups without changing receiver members.
        mn = self.abc.mn_at(idx)
        group = mn.get("ns_set", 0)
        if mn.get("kind") == 0x09 and 0 < group < len(self.abc.ns_sets):
            choices = self.abc.ns_sets[group]
            local = {self.abc.mn_qname(i) for i in self._exported_slots.get(self.abc.mn_name(idx), ())
                     if self.abc.mn_at(i).get("ns") in choices}
            if len(local) == 1:
                return next(iter(local))
            if len(choices) == 1 and 0 < choices[0] < len(self.abc.namespaces):
                kind, index = self.abc.namespaces[choices[0]]
                package = self.abc.str_at(index)
                if package and kind in (0x16, 0x17):
                    return package + ":" + self.abc.mn_name(idx)
        return self.mn_name(idx)

    def script_member(self, idx):
        # A Multiname can resolve to a package slot on the script global,
        # but still name an ordinary instance member on a different receiver.
        if self.abc.mn_at(idx).get("kind") != 0x09:
            return ""
        if self.abc.mn_name(idx) not in self._exported_slots:
            return ""
        key = self.lexical_name(idx)
        return key if key != self.mn_name(idx) else ""

    def namespace_export(self, idx: int) -> str:
        mn = self.abc.mn_at(idx)
        if "ns_set" not in mn or not self._namespace_exports:
            return ""
        allowed = self.abc.ns_sets[mn["ns_set"]]
        names = {self.mn_name(i) for i in self._namespace_exports.get(self.abc.mn_name(idx), ())
                 if self.abc.mn_at(i).get("ns") in allowed}
        return next(iter(names)) if len(names) == 1 else ""

    def method_for(self, method_index: int) -> ir.Function:
        """编译并把方法注册成运行时函数（bvnrt_make_function），返回该函数 atom 的 i64。"""
        fn = self.compile_method(method_index)
        return fn

    def compile_method(self, method_index: int) -> ir.Function:
        if method_index in self.compiled:
            return self.compiled[method_index]
        body = self._bodies.get(method_index)
        if body is None:
            raise CodegenError(f"method {method_index} has no body (native/abstract?)")
        mi = self.abc.methods[method_index]
        ir_method, self._hints = _verified_method(self.abc, body, mi.param_types,
                                                   self._call_traits.owners.get(body.method_index), self._call_traits)
        fname = f"{self.prefix}m{self.method_base + method_index}"
        fn = ir.Function(
            self.module,
            ir.FunctionType(I64, [I64, I64, I32, PTRI]),
            name=fname,
        )
        self.compiled[method_index] = fn
        b = ir.IRBuilder(fn.append_basic_block("entry"))
        self._emit_body(fn, b, body, mi, ir_method)
        return fn

    def rejection_entry(self, method_index: int, error_id: int = 1023) -> ir.Function:
        if error_id not in (1023, 1024) and error_id not in FRAME_ERRORS:
            raise CodegenError(f"unsupported deferred verification error {error_id}")
        # Emit only a throwing entry. No argument conversion, scope lookup,
        # prologue or instruction from the rejected method may run.
        if method_index in self.compiled:
            raise CodegenError("method already emitted")
        fn = ir.Function(self.module, ir.FunctionType(I64, [I64, I64, I32, PTRI]),
                         name=f"{self.prefix}m{self.method_base + method_index}")
        b = ir.IRBuilder(fn.append_basic_block("verify_error"))
        label = self.cstr_i8(b, "VerifyError")
        error = b.call(self.fn("bvnrt_new_object", I64, [PTR]), [label])
        string = self.fn("bvnrt_push_string", I64, [PTR])
        write = self.fn("bvnrt_set_property", VOID, [I64, PTR, I64])
        number = b.call(self.fn("bvnrt_push_int", I64, [I32]), [ir.Constant(I32, error_id)])
        for field, value in (("name", b.call(string, [label])), ("errorID", number),
                             ("message", b.call(string, [self.cstr_i8(b, f"Error #{error_id}")]))):
            b.call(write, [error, self.cstr_i8(b, field), value])
        b.call(self.fn("bvnrt_throw", I64, [I64]), [error])
        b.ret(b.call(self.fn("bvnrt_push_undefined", I64, []), []))
        self.compiled[method_index] = fn
        return fn

    def _pair_calls(self, blocks):
        # Large timeline constructors often pass thousands of alternating
        # integers and property reads. Fold only complete argument lists,
        # contained in one basic block with no exceptional edges.
        calls, consumed = {}, set()
        for block in blocks.values():
            code = block.instrs
            for end, call in enumerate(code):
                if call.name not in ("callproperty", "callpropvoid", "callproplex"):
                    continue
                argc = call.operands[1]
                start = end - 3 * (argc // 2)
                if argc < 512 or argc % 2 or start < 0:
                    continue
                pairs = []
                for i in range(start, end, 3):
                    number, receiver, field = code[i:i+3]
                    if (number.name not in ("pushbyte", "pushshort") or receiver.name != "getlocal0" or
                            field.name != "getproperty" or self.abc.mn_at(field.operands[0]).get("kind") not in (7, 9)):
                        break
                    n = number.operands[0]
                    pairs.append((n, self.mn_name(field.operands[0])))
                else:
                    calls[call.offset] = pairs
                    consumed.update(ins.offset for ins in code[start:end])
        return calls, consumed

    def _fill_pairs(self, b, locals_buf, argv, pairs, offset):
        # Preserve getter order, re-entrancy and the first throwing read.
        # A single packed string avoids a relocation per entry.
        table, names, pos = [], [], 0
        for n, name in pairs:
            table.extend((n, pos))
            names.append(name)
            pos += len(name.encode("utf-8")) + 1
        strings = self.cstr_i8(b, "\x00".join(names))
        ty = ir.ArrayType(I32, len(table))
        indices = ir.GlobalVariable(self.module, ty, name=f"{b.function.name}_pairs_{offset}")
        indices.linkage = "internal"
        indices.global_constant = True
        indices.initializer = ir.Constant(ty, table)
        zero, one = ir.Constant(I32, 0), ir.Constant(I32, 1)
        entry = b.block
        loop = b.append_basic_block("pairs")
        fail = b.append_basic_block("pairs_failed")
        done = b.append_basic_block("pairs_done")
        step = b.append_basic_block("pairs_step")
        b.branch(loop)
        b.position_at_end(loop)
        index = b.phi(I32)
        index.add_incoming(zero, entry)
        key = b.add(index, one)
        n = b.load(b.gep(indices, [zero, index]))
        pos = b.load(b.gep(indices, [zero, key]))
        literal = b.call(self.fn("bvnrt_push_int", I64, [I32]), [n])
        b.store(literal, b.gep(argv, [index]))
        obj = b.load(b.gep(locals_buf, [zero, zero]))
        value = b.call(self.fn("bvnrt_get_property_chain", I64, [I64, PTR]), [obj, b.gep(strings, [pos])])
        pending = b.call(self.fn("bvnrt_exception_pending", I32, []), [])
        b.cbranch(b.icmp_unsigned("!=", pending, zero), fail, step)
        b.position_at_end(fail)
        b.ret(b.call(self.fn("bvnrt_push_undefined", I64, []), []))
        b.position_at_end(step)
        b.store(value, b.gep(argv, [key]))
        nxt = b.add(key, one)
        index.add_incoming(nxt, step)
        b.cbranch(b.icmp_unsigned("<", nxt, ir.Constant(I32, len(table))), loop, done)
        b.position_at_end(done)

    # ---- 主代码生成 ----
    def _emit_body(self, fn: ir.Function, b: ir.IRBuilder, body, mi, ir_method: MethodIR) -> None:
        self._cur_method_class = self._declaring_class(body.method_index)
        self._cur_body = body
        self._products = self._hints.products
        self._integer_results = {}
        # Limit speculative branches to arithmetic-heavy methods. Typed
        # operands and integer constants can always be lowered directly.
        self._integer_kernel = sum(i.name in ("bitand", "bitor", "bitxor", "lshift", "rshift", "urshift")
                                   for i in ir_method.instructions) >= 3
        # Speculate only inside loops. A backward edge can cross another
        # branch or a handler, so the actual type is rechecked on each use.
        self._loop_ops = set()
        start = None
        for i in reversed(ir_method.instructions):
            for target in i.targets:
                if target <= i.offset:
                    start = target if start is None else min(start, target)
            if start is not None:
                if i.offset >= start:
                    self._loop_ops.add(i.offset)
                else:
                    start = None
        self._global_layout = (self._script_slots(body.method_index)
                               if any(op.name in ("getglobalscope", "getglobalslot", "setglobalslot")
                                      for op in ir_method.instructions) else {})
        self._cur_plan = self.lexicals.plan(body, ir_method) if self.lexicals else {}
        self._activation = None
        self._rest_calls = self.lexicals.forwarded_rest(body, ir_method, mi) if self.lexicals else set()
        # SROA only promotes entry-block allocas. Placing even a fixed-size
        # operand stack after the first argc branch forces dynamic stack
        # probes and memory traffic on every push/pop in parameterized methods.
        local_count = max(body.local_count, mi.param_count + 1, 1)
        stack_sz = max(ir_method.max_stack, body.max_stack, 8) + 8
        locals_buf = b.alloca(ir.ArrayType(I64, local_count), name="locals")
        stk = b.alloca(ir.ArrayType(I64, stack_sz), name="stk")
        sp = b.alloca(I32, name="sp")
        callee_flags = b.alloca(ir.ArrayType(I64, 2), name="callee_flags") if mi.flags & 1 else None
        # Only this lazily materialized array can escape to apply_rest.
        # Taking its address inside locals_buf would pin every local to memory.
        self._rest_slot = b.alloca(I64, name="rest") if self._rest_calls else None
        # The default XML namespace is local to a method. Only methods
        # containing dxns/dxnslate need to carry it into property reads.
        self._dxns = None
        if any(i.name in ("dxns", "dxnslate") for block in ir_method.blocks.values() for i in block.instrs):
            self._dxns = b.alloca(I64, name="dxns")
        needs_scope = any(
            ins.name in {"getscopeobject", "getouterscope", "newfunction", "pushwith", "newcatch"}
            or (ins.name in {"getlex", "findpropstrict", "findproperty"}
                and ins.offset not in self._cur_plan)
            for block in ir_method.blocks.values() for ins in block.instrs
        )
        scope_stk = scope_sp = None
        if needs_scope:
            # The prefix may already contain the declaring class and up to
            # 32 captured scopes before this body pushes any of its own.
            local_scopes = max(1, body.max_scope_depth - body.init_scope_depth)
            scope_stk = b.alloca(ir.ArrayType(I64, 33 + local_scopes), name="scope")
            scope_sp = b.alloca(I32, name="scope_sp")
            sc_i = b.alloca(I32, name="sc_i")
        if self.lexicals and self.lexicals.label_query(body, ir_method, mi):
            answer = b.call(self.fn("bvnrt_query_frame_label", I64, [I32, PTRI]), list(fn.args[2:]))
            done = b.append_basic_block("labels_done")
            general = b.append_basic_block("labels_general")
            known = b.call(self.fn("bvnrt_is_not_undefined", I32, [I64]), [answer])
            b.cbranch(b.icmp_unsigned("!=", known, ir.Constant(I32,0)),done,general)
            b.position_at_end(done)
            b.ret(answer)
            b.position_at_end(general)
        undef_fn = self.fn("bvnrt_push_undefined", I64, [])
        und = b.call(undef_fn, [])
        if self._dxns is not None:
            b.store(und, self._dxns)
        if self._rest_slot is not None:
            b.store(und, self._rest_slot)
        for i in range(local_count):
            b.store(und, b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, i)]))
        # local0 = this
        b.store(fn.args[0], b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, 0)]))
        # local[1..] = argv
        argc = fn.args[2]
        argv = fn.args[3]
        # Native calls pass argv by pointer. KeyConfigVO.setKeys, for example,
        # has ten arguments, including superKill and beckons at positions 9/10.
        for i in range(mi.param_count):
            has = b.icmp_signed(">", argc, ir.Constant(I32, i))
            set_bb = b.append_basic_block(f"arg{i}_set")
            cont_bb = b.append_basic_block(f"arg{i}_cont")
            b.cbranch(has, set_bb, cont_bb)
            b.position_at_end(set_bb)
            v = b.load(b.gep(argv, [ir.Constant(I32, i)]))
            b.store(v, b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, i + 1)]))
            b.branch(cont_bb)
            b.position_at_end(cont_bb)
        # AVM2 HAS_OPTIONAL（flags 0x08）：最后 optional_count 个参数在调用方省略时填默认值。
        # 原版大量依赖默认参数（如 FighterMcCtrler.idle(frame:String = "站立")），缺省 undefined 会走错逻辑分支。
        opt = list(getattr(mi, "options", []) or [])
        if (mi.flags & 0x08) and opt:
            opt_start = mi.param_count - len(opt)
            for k, (vindex, vkind) in enumerate(opt):
                pi = opt_start + k
                if pi < 0 or pi + 1 >= local_count:
                    continue
                has = b.icmp_signed(">", fn.args[2], ir.Constant(I32, pi))
                set_bb = b.append_basic_block(f"opt{pi}_set")
                cont_bb = b.append_basic_block(f"opt{pi}_cont")
                b.cbranch(has, cont_bb, set_bb)
                b.position_at_end(set_bb)
                # 默认值按 ABC 常量池取值（vkind: 1 UTF8, 3 Int, 4 UInt, 6 Double, 0A False, 0B True, 0C Null）
                dv = None
                try:
                    if vkind == 0x01:
                        dv = self.string_atom(b, self.abc.str_at(vindex))
                    elif vkind == 0x03 and 0 < vindex < len(self.abc.integers):
                        dv = b.call(self.fn("bvnrt_push_int", I64, [I32]), [ir.Constant(I32, int(self.abc.integers[vindex]))])
                    elif vkind == 0x04 and 0 < vindex < len(self.abc.uints):
                        dv = b.call(self.fn("bvnrt_push_uint", I64, [I64]), [ir.Constant(I64, int(self.abc.uints[vindex]))])
                    elif vkind == 0x06 and 0 < vindex < len(self.abc.doubles):
                        dv = b.call(self.fn("bvnrt_push_double", I64, [ir.DoubleType()]), [ir.Constant(ir.DoubleType(), float(self.abc.doubles[vindex]))])
                    elif vkind == 0x0A:
                        dv = b.call(self.fn("bvnrt_push_false", I64, []), [])
                    elif vkind == 0x0B:
                        dv = b.call(self.fn("bvnrt_push_true", I64, []), [])
                    elif vkind == 0x0C:
                        dv = b.call(self.fn("bvnrt_push_null", I64, []), [])
                    else:
                        dv = b.call(self.fn("bvnrt_push_undefined", I64, []), [])
                except Exception:
                    dv = b.call(self.fn("bvnrt_push_undefined", I64, []), [])
                b.store(dv, b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, pi + 1)]))
                b.branch(cont_bb)
                b.position_at_end(cont_bb)
        # AVM2 applies declared parameter types after filling optional
        # arguments. This also covers property setters called by AS3.
        for index, type_id in enumerate(mi.param_types, 1):
            kind = self.abc.mn_qname(type_id)
            if kind in self._scalar_types:
                local = b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, index)])
                value = b.load(local)
                b.store(self._scalar_value(b, value, kind), local)
                if kind in _NUMERIC_TYPES or kind == "String":
                    # A dynamic call converts left to right. A throwing hook
                    # must prevent the next conversion, even before entry.
                    with b.if_then(_can_convert_object(b, value), likely=False):
                        pending = b.call(self.fn("bvnrt_exception_pending", I32, []), [])
                        with b.if_then(b.icmp_signed("!=", pending, ir.Constant(I32, 0))):
                            b.ret(und)
            elif self._is_reference(type_id):
                local = b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, index)])
                value = self._reference_op(b, b.load(local), type_id)
                b.store(value, local)
                # An argument error must escape to the caller before binding
                # arguments, executing the callee or evaluating later formals.
                pending = b.call(self.fn("bvnrt_exception_pending", I32, []), [])
                with b.if_then(b.icmp_signed("!=", pending, ir.Constant(I32, 0)), likely=False):
                    b.ret(und)
        # NEED_ARGUMENTS captures all supplied values, including extra
        # arguments. Defaults assigned to missing parameters stay local.
        if mi.flags & 0x01:
            args_idx = mi.param_count + 1
            if args_idx < local_count:
                args_arr = b.call(self.fn("bvnrt_rest_array", I64, [I32, PTRI, I32]),
                                  [argc, argv, ir.Constant(I32, 0)])
                # AIR snapshots supplied, coerced formals, then untouched
                # extra values. Neither default values nor later assignments
                # to the formals are aliases of the arguments array.
                zero = ir.Constant(I32, 0)
                for i, type_id in enumerate(mi.param_types):
                    if self.abc.mn_qname(type_id) in self._scalar_types or self._is_reference(type_id):
                        with b.if_then(b.icmp_signed(">", argc, ir.Constant(I32, i))):
                            formal = b.load(b.gep(locals_buf, [zero, ir.Constant(I32, i+1)]))
                            b.call(self.fn("bvnrt_array_set", VOID, [I64, I32, I64]),
                                   [args_arr, ir.Constant(I32, i), formal])
                # Only this fresh arguments array has a non-enumerable
                # callee. Existing AOTs keep their original ABI.
                b.call(self.fn("bvnrt_set_property", VOID, [I64, PTR, I64]),
                       [args_arr, self.cstr_i8(b, "callee"), fn.args[1]])
                flags = b.gep(callee_flags, [zero, zero])
                b.store(self.string_atom(b, "callee"), flags)
                b.store(b.call(self.fn("bvnrt_push_false", I64, []), []),
                        b.gep(callee_flags, [zero, ir.Constant(I32, 1)]))
                b.call(self.fn("bvnrt_call_method", I64, [I64, PTR, I32, PTRI]),
                       [args_arr, self.cstr_i8(b, "setPropertyIsEnumerable"), ir.Constant(I32, 2), flags])
                b.store(args_arr, b.gep(locals_buf, [zero, ir.Constant(I32, args_idx)]))
        # AVM2 NEED_REST（method flags 0x04）：local[param_count+1] 放 argv[param_count..argc) 组成的 Array；
        # 原版大量使用 ...params（如 GameInputer.callVoid("initlize", stage)），是 flash API 与战斗链硬需求。
        if mi.flags & 0x04 and not self._rest_calls:
            rest_idx = mi.param_count + 1
            if rest_idx < local_count:
                rest_arr = b.call(self.fn("bvnrt_rest_array", I64, [I32, PTRI, I32]),
                                  [argc, argv, ir.Constant(I32, mi.param_count)])
                b.store(rest_arr, b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, rest_idx)]))

        b.store(ir.Constant(I32, 0), sp)
        # 作用域栈：pushscope 压入（this 等对象），getlex/findpropstrict 沿它查找。
        # 闭包调用时 fn.args[1] 传入捕获的作用域环境对象；入口处复制其条目到本帧作用域栈。
        # Bindings proved by the verifier use the receiver or a class slot
        # directly. Only an actual scope read or closure needs the full chain.
        needs_class = needs_scope or any(kind == "class" for kind, _ in self._cur_plan.values())
        if needs_scope:
            b.store(ir.Constant(I32, 0), scope_sp)
        # AVM2：方法作用域链包含声明类的类对象（类内静态 slot 通过 findproperty 按名查找）
        cls_qn = self._cur_method_class or ""
        self._cur_class_atom = None
        if cls_qn and needs_class:
            cscope = b.call(self.fn("bvnrt_class_scope", I64, [PTR]), [self.cstr_i8(b, cls_qn)])
            self._cur_class_atom = cscope
        if needs_scope and self._cur_class_atom is not None:
            isnu = b.call(self.fn("bvnrt_is_not_undefined", I32, [I64]), [cscope])
            push_cs = b.append_basic_block("cls_scope_set")
            skip_cs = b.append_basic_block("cls_scope_skip")
            b.cbranch(b.icmp_signed("!=", isnu, ir.Constant(I32, 0)), push_cs, skip_cs)
            b.position_at_end(push_cs)
            b.store(cscope, b.gep(scope_stk, [ir.Constant(I32, 0), ir.Constant(I32, 0)]))
            b.store(ir.Constant(I32, 1), scope_sp)
            b.branch(skip_cs)
            b.position_at_end(skip_cs)
        if needs_scope:
            # 闭包捕获作用域：仅当 fn.args[1] 为对象时加载（用一次性循环，非闭包调用 slot 全为 undefined）
            env_fn = self.fn("bvnrt_closure_parent_scope", I64, [I64, I32])
            notu_fn = self.fn("bvnrt_is_not_undefined", I32, [I64])
            b.store(b.load(scope_sp), sc_i)
            sc_hdr = b.append_basic_block("sc_hdr")
            sc_body = b.append_basic_block("sc_body")
            sc_done = b.append_basic_block("sc_done")
            # Non-closure AOT calls carry a null environment. Avoid two runtime
            # calls at the start of every getter, setter and input query.
            b.cbranch(b.icmp_unsigned("!=", fn.args[1], ir.Constant(I64, 0)), sc_hdr, sc_done)
            b.position_at_end(sc_hdr)
            iv = b.load(sc_i)
            vv = b.call(env_fn, [fn.args[1], iv])
            hv = b.call(notu_fn, [vv])
            b.cbranch(b.icmp_signed("!=", hv, ir.Constant(I32, 0)), sc_body, sc_done)
            b.position_at_end(sc_body)
            b.store(vv, b.gep(scope_stk, [ir.Constant(I32, 0), iv]))
            b.store(b.add(iv, ir.Constant(I32, 1)), scope_sp)
            b.store(b.add(iv, ir.Constant(I32, 1)), sc_i)
            b.cbranch(b.icmp_signed("<", iv, ir.Constant(I32, 31)), sc_hdr, sc_done)
            b.position_at_end(sc_done)
        # getscopeobject is relative to this body's local scope stack, not
        # the captured outer scopes used by getlex. A catch re-enters with
        # the same outer prefix and pushes its own activation again.
        self._scope_base = b.load(scope_sp) if needs_scope else None

        zero = ir.Constant(I32, 0)
        # 当前 IRBuilder：每个基本块会换 builder，助手通过 holder 使用当前它
        cur_holder = [b]
        scope_holder = [scope_stk, scope_sp]

        def _slot(bld, i):
            return bld.gep(stk, [zero, i])

        def push(v):
            bld = cur_holder[0]
            i = bld.load(sp)
            bld.store(bld.add(i, ir.Constant(I32, 1)), sp)
            bld.store(v, _slot(bld, i))

        def pop():
            bld = cur_holder[0]
            i = bld.load(sp)
            ni = bld.sub(i, ir.Constant(I32, 1))
            bld.store(ni, sp)
            return bld.load(_slot(bld, ni))

        def peek(n=0):
            bld = cur_holder[0]
            i = bld.load(sp)
            idx = bld.sub(bld.sub(i, ir.Constant(I32, 1)), ir.Constant(I32, n))
            return bld.load(_slot(bld, idx))

        # All argument arrays are borrowed synchronously by the call that
        # immediately follows. An alloca inside a loop grew the native stack
        # on every iteration even for a zero-argument call.
        max_args = max((ins.operands[-1] for block in ir_method.blocks.values() for ins in block.instrs
                        if ins.name in _CALL_OPS and ins.offset not in self._rest_calls), default=0)
        if max_args > body.max_stack:
            raise CodegenError("argument list exceeds operand stack")
        arg_space = None
        self._pairs, consumed = {}, set()
        if max_args >= 512 and self._dxns is None and not body.exceptions:
            self._pairs, consumed = self._pair_calls(ir_method.blocks)
        def alloc_argv(values=(), *, reserve=False):
            nonlocal arg_space
            bld = cur_holder[0]
            if not values and not reserve:
                return ir.Constant(PTRI, None)
            if len(values) > max_args or max_args > stack_sz:
                raise CodegenError("argument list exceeds operand stack")
            if arg_space is None:
                entry = ir.IRBuilder(fn.entry_basic_block)
                entry.position_at_start(fn.entry_basic_block)
                arg_space = entry.alloca(ir.ArrayType(I64, max_args), name="argv_space")
            arr = arg_space
            for i, v in enumerate(values):
                bld.store(v, bld.gep(arr, [ir.Constant(I32, 0), ir.Constant(I32, i)]))
            return bld.gep(arr, [ir.Constant(I32, 0), ir.Constant(I32, 0)])

        # 预建基本块
        blocks = ir_method.blocks
        starts = sorted(blocks)
        block_bb = {s: b.append_basic_block(f"bb_{s}") for s in starts}
        if starts:
            b.branch(block_bb[starts[0]])
        else:
            b.ret(und)

        SKIP = {"bkptline", "debugline", "debugfile", "debug", "label", "nop", "bkpt", "timestamp"}
        # Handler order is the ABC exception table order, including when
        # ranges overlap. The first type match receives the thrown atom.
        exc_handlers = []
        for ex in body.exceptions:
            if ex["target"] not in blocks:
                continue
            exc_handlers.append((ex.get("from", 0), ex.get("to", len(body.code)), ex.get("target", 0), ex.get("var", 0), ex.get("type", 0)))
        protected_return = self.abc.mn_qname(mi.return_type) if exc_handlers else None
        exc_fn_pending = self.fn("bvnrt_exception_pending", I32, [])
        exc_fn_take = self.fn("bvnrt_exception_take", I64, [])
        MAY_THROW = _MOPS | {"esc_xattr", "esc_xelem", "finddef", "callstatic", "getouterscope",
                     "sxi1", "sxi8", "sxi16", "convert_f", "unplus", "convert_f4", "callproperty", "callpropvoid", "callproplex", "call", "constructprop", "construct",
                     "constructsuper", "getsuper", "setsuper", "callsuper", "callsupervoid",
                     "throw", "getproperty", "getproperty_dyn", "setproperty", "applytype",
                     "initproperty", "deleteproperty", "getdescendants", "checkfilter", "dxnslate",
                     "instanceof", "istype", "astype", "convert_o", "pushwith",
                     "astypelate", "istypelate", "newclass", "coalesce", "getslot", "setslot",
                     # String conversion and "in" can run a user key's toString or valueOf.
                     "convert_s", "coerce_s", "in"}
        for s in starts:
            blk = blocks[s]
            cur = ir.IRBuilder(block_bb[s])
            cur_holder[0] = cur
            previous = None
            for ins in blk.instrs:
                if ins.name in SKIP or ins.offset in consumed:
                    continue
                guard = _numeric_guard(cur, self.mn_name, ins, peek, locals_buf,
                                       protected_return, self._hints.guards)
                return_atom = self._emit_one(ins, cur, push, pop, peek, locals_buf, block_bb,
                                        starts, alloc_argv, scope_holder, previous)
                if (self._products and ins.offset in self._products.reads
                        and ins.offset in self._products.steps):
                    # A slot can have separate global and instance paths.
                    # Read the joined stack value, never one arm's result.
                    value = peek()
                    self._integer_results[ins.offset] = value, self._integer_check(cur, value)
                previous = ins
                # 注意：分支/跳转类指令会把 builder 重定位到新 dead 块（cur.block 改变），
                # 但异常检查必须留在“当前指令所在块”（用 cur_holder[0]），否则会生成不可达代码。
                cur = cur_holder[0]
                # 异常检查：在可能抛出的指令之后
                # Check immediately, before evaluating any later operands.
                lookup = (ins.name in ("getlex", "findpropstrict", "findproperty")
                          and ins.offset not in self._cur_plan)
                # Return-value coercion still belongs to the protected range
                # of the current instruction. Do not return before its catch.
                typed_string = ((ins.name == "coerce" and self.mn_name(ins.operands[0]) == "String") or
                                (ins.name == "returnvalue" and protected_return == "String"))
                typed_reference = ((ins.name == "coerce" and self._is_reference(ins.operands[0])) or
                                   (ins.name == "returnvalue" and self._is_reference(mi.return_type)))
                may_throw = guard is not None or ins.name in MAY_THROW or lookup or typed_string or typed_reference
                if may_throw and not cur.block.is_terminated:
                    cont = cur.append_basic_block(f"exc_cont_{ins.offset}")
                    if guard is not None:
                        check = cur.append_basic_block(f"conversion_{ins.offset}")
                        cur.cbranch(guard, check, cont).set_weights([1, 100])
                        cur.position_at_end(check)
                    pending = cur.call(exc_fn_pending, [])
                    cond = cur.icmp_signed("!=", pending, ir.Constant(I32, 0))
                    cand = [h for h in exc_handlers if h[0] <= ins.offset < h[1]]
                    if cand:
                        h = cand[0]
                        hbb = cur.append_basic_block(f"exc_{ins.offset}_{h[2]}")
                        cur.cbranch(cond, hbb, cont)
                        cur.position_at_end(hbb)
                        ev = cur.call(exc_fn_take, [])
                        # 注意：异常表的 var 字段是名字常量池索引（非局部寄存器）；异常值压入操作数栈，
                        # 由 catch 块自己的 newcatch/swap/setslot 序列写入 activation 槽。
                        # The catch handler restores only its local scopes.
                        if scope_sp is not None:
                            cur.store(self._scope_base, scope_sp)
                        cur.store(ev, cur.gep(stk, [zero, zero]))
                        cur.store(ir.Constant(I32, 1), sp)
                        # A type mismatch must not consume the exception.
                        for _, _, target, _, catch_type in cand:
                            if not catch_type:
                                cur.branch(block_bb[target])
                                break
                            name = self.cstr_i8(cur, self.mn_name(catch_type))
                            cls = cur.call(self.fn("bvnrt_class_scope", I64, [PTR]), [name])
                            found = cur.call(self.fn("bvnrt_is_not_undefined", I32, [I64]), [cls])
                            test = cur.append_basic_block("catch_test")
                            next_test = cur.append_basic_block("catch_next")
                            cur.cbranch(cur.icmp_signed("!=", found, zero), test, next_test)
                            cur.position_at_end(test)
                            result = cur.call(self.fn("bvnrt_op_istype", I64, [I64, I64]), [ev, cls])
                            match = cur.call(self.fn("bvnrt_to_bool", I32, [I64]), [result])
                            cur.cbranch(cur.icmp_signed("!=", match, zero), block_bb[target], next_test)
                            cur.position_at_end(next_test)
                        else:
                            cur.call(self.fn("bvnrt_throw", I64, [I64]), [ev])
                            cur.ret(und)
                        cur.position_at_end(cont)
                    else:
                        # 无 handler：立即返回 undefined（未捕获异常向上传播由调用方检查）
                        hbb = cur.append_basic_block(f"uncaught_{ins.offset}")
                        cur.cbranch(cond, hbb, cont)
                        cur.position_at_end(hbb)
                        cur.ret(und)
                        cur.position_at_end(cont)
                # Branching or writing an incremented local must wait until
                # the conversion has completed without throwing.
                if ins.name == "returnvalue":
                    cur.ret(return_atom)
                elif ins.name in _NUMERIC_LOCALS:
                    cur.store(*return_atom)
                elif ins.name in _COMPARE_BRANCHES or ins.name in ("ifstricteq", "ifstrictne"):
                    cur.cbranch(*return_atom)
                if cur.block.is_terminated:
                    break
            if not cur.block.is_terminated:
                # 检查块内是否已有终结分支（_emit_one 在分支后重定位到了 dead 块）
                nxts = [x for x in starts if x > s]
                if nxts:
                    cur.branch(block_bb[nxts[0]])
                else:
                    cur.ret(und)

    def _property_read(self, b, obj, name, previous):
        """Keep references from boxed Number receivers stable across reads."""
        def chain():
            return b.call(self.fn("bvnrt_get_property_chain", I64, [I64, PTR]),
                          [obj, self.cstr_i8(b, name)])

        # A Number read from a typed activation slot is freshly boxed by
        # AIR. Locals and late-indexed values already carry their box.
        member = name.removeprefix("http://adobe.com/AS3/2006/builtin:")
        if previous is None or member not in ("toString", "valueOf", "toFixed", "toPrecision",
                                               "toExponential", "toLocaleString"):
            return chain()
        local = previous.name in ("getlocal", "getlocal0", "getlocal1", "getlocal2", "getlocal3")
        indexed = (previous.name == "getproperty" and
                   self.abc.mn_at(previous.operands[0]).get("kind") == 0x1B)
        if not (local or indexed):
            return chain()

        # Preserve normal QName/trait resolution for objects. Only a numeric
        # receiver needs the runtime's identity-preserving dynamic lookup.
        key = b.and_(obj, ir.Constant(I64, 0xffff00000000000f))
        double = b.icmp_unsigned("!=", b.and_(obj, ir.Constant(I64, 0xffff000000000000)),
                                 ir.Constant(I64, BOX))
        integer = b.or_(b.icmp_unsigned("==", key, ir.Constant(I64, BOX | T_INT)),
                        b.icmp_unsigned("==", key, ir.Constant(I64, BOX | T_UINT)))
        with b.if_else(b.or_(double, integer)) as (number, ordinary):
            with number:
                method = b.call(self.fn("bvnrt_get_property_dyn", I64, [I64, I64]),
                                [obj, self.string_atom(b, member)])
                method_block = b.block
            with ordinary:
                value = chain()
                value_block = b.block
        result = b.phi(I64)
        result.add_incoming(method, method_block)
        result.add_incoming(value, value_block)
        return result

    @staticmethod
    def _both(b, left, right):
        return right if left is None else left if right is None else b.and_(left, right)

    def _integer_operand(self, b, source, atom, valid=None):
        if source is None:
            return atom
        low, guard = self._integer_results[source]
        guard = self._both(b, guard, valid)
        return low if guard is None else b.select(guard, low, atom)

    def _integer_step(self, b, inputs, at, args, valid=None):
        # Keep the unrounded low word in SSA. The Number result goes to
        # the normal stack and can escape to untyped locals or user code.
        operands = []
        for source, value in zip(inputs, args):
            if source is not None:
                value, guard = self._integer_results[source]
                valid = self._both(b, valid, guard)
            operands.append(value)
        low = operands[0]
        if len(operands) == 2:
            x, y = (self._int_payload(b, v) for v in operands)
            low = self._int_atom(b, b.mul(x, y))
        self._integer_results[at] = (low, valid)

    def _prepare_product_cast(self, b, ins, base, args):
        at, plan = ins.offset, self._products
        if not plan or at in plan.reads or (at not in plan.steps and at not in plan.casts):
            return None
        kind = self.abc.mn_qname(ins.operands[0])
        code = ("", "int", "uint", "Number").index(kind)
        check = self.fn("bvnrt_numeric_builtin", I32, [I64, I32])
        builtin = b.call(check, [base, ir.Constant(I32, code)])
        valid = b.icmp_signed("!=", builtin, ir.Constant(I32, 0))
        if at in plan.casts:
            args[0] = self._integer_operand(b, plan.consumers[at][1], args[0], valid)
        if at in plan.steps:
            if kind == "Number":
                self._integer_step(b, plan.steps[at], at, args, valid)
            else:
                return valid  # record the checked result after the call
        return None

    def _finish_product_cast(self, b, ins, valid, result):
        if valid is not None:
            self._integer_results[ins.offset] = (result, b.and_(valid, self._integer_check(b, result)))

    def _early_arguments(self, ins):
        # AIR's verifier coerces arguments on the caller's operand stack
        # from top to bottom when the receiver has a known method signature.
        # The dynamic fallback (including Function.apply) is left to right.
        return self._call_traits.early_arguments(self._hints.direct, ins)

    def _emit_one(self, ins: Instruction, b: ir.IRBuilder, push, pop, peek, locals_buf, block_bb, starts, alloc_argv, scope_holder=None, previous=None):
        name = ins.name
        op = ins.operands
        plan = self._products
        step = plan.steps.get(ins.offset) if plan else None
        if plan and ins.offset in plan.consumers and ins.offset not in plan.casts:
            uses = plan.consumers[ins.offset]
            ordinary_pop, position = pop, 0

            def pop():
                nonlocal position
                position += 1
                return self._integer_operand(b, uses.get(position), ordinary_pop())

        _cur = b
        decl_cls = self._declaring_class(getattr(ins, "method_index", -1)) or ""
        if not decl_cls:
            decl_cls = getattr(self, "_cur_method_class", "")
        last_bb = block_bb[starts[-1]]
        scope_stk, scope_sp = (scope_holder if scope_holder else (None, None))

        def target_bb(t):
            return block_bb.get(t, last_bb)

        def property_name():
            # AVM2 places a late name between the receiver and the arguments.
            # RTQName(L) also has a namespace atom directly below the name.
            kind = self.abc.mn_at(op[0])["kind"]
            late = kind in (0x1B, 0x1C, 0x11, 0x12)
            if kind in (0x0F, 0x10, 0x11, 0x12):
                key = pop() if late else self.string_atom(b, self.abc.mn_name(op[0]))
                qualify = self.fn("bvnrt_qualified_key", I64, [I64, I64])
                return b.call(qualify, [pop(), key]), "_dyn"
            if late:
                return pop(), "_dyn"
            key = (self.lexical_name(op[0]) if name in ("findpropstrict", "findproperty", "finddef")
                   else self.mn_name(op[0]))
            return self.cstr_i8(b, key), ""

        if name in ("getlocal",):
            push(b.load(b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, op[0])])))
        elif name in ("getlocal0", "getlocal1", "getlocal2", "getlocal3"):
            n = int(name[-1])
            push(b.load(b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, n)])))
        elif name == "setlocal":
            v = pop()
            b.store(v, b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, op[0])]))
        elif name in ("setlocal0", "setlocal1", "setlocal2", "setlocal3"):
            n = int(name[-1])
            v = pop()
            b.store(v, b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, n)]))
        elif name in ("pushbyte", "pushshort"):
            number = op[0]
            push(self._int_atom(b, number))
        elif name == "pushint":
            push(self._int_atom(b, self.abc.integers[op[0]]))
        elif name == "pushuint":
            push(self._int_atom(b, self.abc.uints[op[0]], True))
        elif name == "pushfloat":
            push(ir.Constant(I64, from_double(self.abc.floats[op[0]])))
        elif name == "pushfloat4":
            lanes = [ir.Constant(I64, from_double(x)) for x in self.abc.float4s[op[0]]]
            push(b.call(self.fn("bvnrt_float4", I64, [I64] * 4), lanes))
        elif name in _MOPS:
            addr = pop()
            val = pop() if name.startswith("s") else ir.Constant(I64, 0)
            result = b.call(self.fn("bvnrt_memory_op", I64, [I32, I64, I64]),
                            [ir.Constant(I32, ins.opcode), addr, val])
            if name.startswith("l"):
                push(result)
        elif name in ("sxi1", "sxi8", "sxi16"):
            value = b.call(self.fn("bvnrt_to_i32", I32, [I64]), [pop()])
            narrow = b.trunc(value, ir.IntType(int(name[3:])))
            push(b.call(self.fn("bvnrt_push_int", I64, [I32]), [b.sext(narrow, I32)]))
        elif name in ("convert_f", "convert_f4", "unplus", "esc_xelem", "esc_xattr"):
            push(b.call(self.fn("bvnrt_extended_conversion", I64, [I32, I64]),
                        [ir.Constant(I32, ins.opcode), pop()]))
        elif name == "pushdouble":
            d = self.abc.doubles[op[0]]
            push(ir.Constant(I64, from_double(d)))
        elif name == "pushnamespace":
            push(self.string_atom(b, self.abc.str_at(self.abc.namespaces[op[0]][1])))
        elif name == "pushstring":
            push(self.string_atom(b, self.abc.str_at(op[0])))
        elif name == "pushtrue":
            push(b.call(self.fn("bvnrt_push_true", I64, []), []))
        elif name == "pushfalse":
            push(b.call(self.fn("bvnrt_push_false", I64, []), []))
        elif name == "pushnull":
            push(b.call(self.fn("bvnrt_push_null", I64, []), []))
        elif name == "pushundefined":
            push(b.call(self.fn("bvnrt_push_undefined", I64, []), []))
        elif name == "pushnan":
            push(b.call(self.fn("bvnrt_push_nan", I64, []), []))
        elif name == "pop":
            pop()
        elif name == "dup":
            push(peek(0))
        elif name == "swap":
            a = pop(); c = pop(); push(a); push(c)
        elif name in ("dxns", "dxnslate"):
            if name == "dxns":
                uri = self.string_atom(b, self.abc.str_at(op[0]))
            else:
                uri = b.call(self.fn("bvnrt_convert_string", I64, [I64]), [pop()])
            b.store(uri, self._dxns)
        elif name == "checkfilter":
            # E4X filters must validate the receiver before evaluating the predicate.
            push(b.call(self.fn("bvnrt_check_filter", I64, [I64]), [pop()]))
        elif name in ("pushscope", "pushwith"):
            # 作用域栈压入（栈顶对象，如 this）；AVM2 pushscope 弹栈且不压回操作数栈
            obj = pop()
            if scope_stk is not None:
                if name == "pushwith":
                    # Check even when the body never performs a lookup. An
                    # exception restores the saved outer prefix before catch.
                    obj = b.call(self.fn("bvnrt_convert_object", I64, [I64]), [obj])
                    # A scope entry is not an exposed AS3 value. Use a
                    # separate quiet-NaN prefix to carry its lookup mode
                    # into closures without changing its object identity.
                    obj = self._scope_marker(b, obj, BOX)
                i = b.load(scope_sp)
                b.store(obj, b.gep(scope_stk, [ir.Constant(I32, 0), i]))
                b.store(b.add(i, ir.Constant(I32, 1)), scope_sp)
        elif name == "popscope":
            if scope_stk is not None:
                i = b.load(scope_sp)
                b.store(b.sub(i, ir.Constant(I32, 1)), scope_sp)
        elif name == "getglobalscope":
            push(b.call(self.fn("bvnrt_get_global", I64, []), []))
        elif name == "getouterscope":
            value = b.call(self.fn("bvnrt_outer_scope", I64, [I32, I32, I32, PTRI]),
                           [ir.Constant(I32, op[0]), ir.Constant(I32, self._cur_body.init_scope_depth),
                            self._scope_base, b.bitcast(scope_stk, PTRI)])
            push(self._scope_marker(b, value, WITH_BOX))
        elif name == "finddef":
            push(b.call(self.fn("bvnrt_find_prop_holder", I64, [I32, PTR, PTRI, I32]),
                        [ir.Constant(I32, 0), self.cstr_i8(b, self.mn_name(op[0])),
                         ir.Constant(PTRI, None), ir.Constant(I32, 1)]))
        elif name == "getscopeobject":
            # AVM2: getscopeobject index -> scopeBase[index]（自栈底 0 起，非自顶向下）
            depth = op[0] if op else 0
            if scope_stk is not None:
                i = b.load(scope_sp)
                idx = b.add(self._scope_base, ir.Constant(I32, depth))
                idx = b.select(b.icmp_signed("<", idx, i), idx, ir.Constant(I32, 0))
                value = b.load(b.gep(scope_stk, [ir.Constant(I32, 0), idx]))
                push(self._scope_marker(b, value, WITH_BOX))
            else:
                push(b.call(self.fn("bvnrt_get_global", I64, []), []))
        elif ins.offset in self._cur_plan and name in ("getlex", "findpropstrict", "findproperty"):
            kind, value = self._cur_plan[ins.offset]
            if kind == "type":
                push(b.call(self.fn("bvnrt_class_scope", I64, [PTR]), [self.cstr_i8(b, value)]))
            else:
                obj = (b.function.args[0] if kind=="self" else
                       self._activation if kind=="activation" else self._cur_class_atom)
                if name == "getlex":
                    push(b.call(self.fn("bvnrt_get_slot", I64, [I64, I32]), [obj, ir.Constant(I32, value)]))
                else:
                    push(obj)
        elif name in ("findpropstrict", "findproperty"):
            # 沿作用域链查找名称：命中则压入持有该属性的对象（作用域对象）；strict 未命中抛 ReferenceError。
            nm, suffix = property_name()
            strict = 1 if name == "findpropstrict" else 0
            if scope_stk is not None:
                cnt = b.load(scope_sp)
                arr = b.bitcast(scope_stk, PTRI)
                holder = self.fn("bvnrt_find_prop_holder" + suffix, I64, [I32, nm.type, PTRI, I32])
                push(b.call(holder, [cnt, nm, arr, ir.Constant(I32, strict)]))
            else:
                push(b.call(self.fn("bvnrt_get_global", I64, []), []))
        elif name == "getlex":
            # 沿作用域链查找名字；找不到回退全局。
            nm = self.cstr_i8(_cur, self.lexical_name(op[0]))
            if scope_stk is not None:
                cnt = b.load(scope_sp)
                arr = b.bitcast(scope_stk, PTRI)
                export = self.namespace_export(op[0])
                fallback = self.cstr_i8(_cur, export) if export else ir.Constant(PTR, None)
                push(b.call(self.fn("bvnrt_getlex", I64, [I32, PTR, PTRI, PTR]), [cnt, nm, arr, fallback]))
            else:
                push(b.call(self.fn("bvnrt_get_global_property", I64, [PTR]), [nm]))
        elif name == "getdescendants" or (name == "getproperty" and
                self.abc.mn_at(op[0]).get("kind") in (0x0d, 0x10, 0x12, 0x1c)):
            # Descendants and direct attribute projections share name resolution.
            # Keep explicit runtime namespaces distinct from '*' and dxns.
            mn = self.abc.mn_at(op[0])
            kind = mn.get("kind")
            attr = kind in (0x0d, 0x0e, 0x10, 0x12, 0x1c)
            late = kind in (0x11, 0x12, 0x1b, 0x1c)
            key = pop() if late else self.string_atom(b, self.abc.mn_name(op[0]) or "*")
            flags = int(attr) | (8 if name == "getproperty" else 0)
            if kind in (0x0f, 0x10, 0x11, 0x12):
                ns = pop()
            elif kind in (0x07, 0x0d) and mn.get("ns"):
                ns = self.string_atom(b, self.abc.str_at(self.abc.namespaces[mn["ns"]][1]))
            elif kind in (0x07, 0x0d) or (not late and not mn.get("name")):
                ns = ir.Constant(I64, 0)
                flags |= 2
            elif self._dxns is not None and not attr:
                ns = b.load(self._dxns)
                flags |= 4
            else:
                ns = ir.Constant(I64, 0)
            select = self.fn("bvnrt_get_descendants", I64, [I64, I64, I64, I32])
            push(b.call(select, [pop(), key, ns, ir.Constant(I32, flags)]))
        elif name == "getproperty":
            # 动态 multiname 栈序（AVM2 规范 / avmplus Interpreter::initMultiname）：
            #   MultinameL (0x1B/0x1C): [object, name]            -> 弹 name 再 object
            #   RTQnameL   (0x11/0x12): [object, namespace, name] -> 弹 name、namespace、object
            #   RTQname    (0x0F/0x10): [object, namespace]       -> 弹 namespace、object，名字取常量池
            kind = self.abc.mn_at(op[0]).get("kind", 7)
            if self._dxns is not None and kind in (0x07, 0x09, 0x1B):
                # Attributes and explicit runtime namespaces are separate from
                # the current element namespace. Keep object keys as atoms.
                late = kind == 0x1B
                key = pop() if late else ir.Constant(I64, 0)
                field = ir.Constant(PTR, None) if late else self.cstr_i8(_cur, self.mn_name(op[0]))
                push(b.call(self.fn("bvnrt_get_property_dxns", I64, [I64, PTR, I64, I64]),
                            [pop(), field, key, b.load(self._dxns)]))
            elif kind in (0x0F, 0x10, 0x11, 0x12, 0x1B, 0x1C):
                key, _ = property_name()
                allowed = self.late_namespace(op[0]) if kind == 0x1b else ""
                if allowed:
                    push(b.call(self.fn("bvnrt_get_scoped", I64, [I64, I64, PTR]),
                                [pop(), key, self.cstr_i8(b, allowed)]))
                else:
                    push(b.call(self.fn("bvnrt_get_property_dyn", I64, [I64, I64]), [pop(), key]))
            elif kind in (0x0D, 0x0E):
                # E4X 属性访问（MultinameA / QNameA）：xml.@id → 以 "@id" 传给运行时
                obj = pop()
                push(b.call(self.fn("bvnrt_get_property", I64, [I64, PTR]), [obj, self.cstr_i8(_cur, "@" + self.mn_name(op[0]))]))
            else:
                obj = pop()
                qualified = self.script_member(op[0])
                if qualified:
                    glob = b.call(self.fn("bvnrt_get_global", I64, []), [])
                    key = b.select(b.icmp_unsigned("==", obj, glob), self.cstr_i8(b, qualified),
                                   self.cstr_i8(b, self.mn_name(op[0])))
                    push(b.call(self.fn("bvnrt_get_property_chain", I64, [I64, PTR]), [obj, key]))
                else:
                    push(self._property_read(b, obj, self.mn_name(op[0]), previous))
        elif name in ("setproperty", "initproperty"):
            # Initializers can populate a const. An ordinary assignment to
            # the same receiver and name must raise ReferenceError #1074.
            store_name = "bvnrt_assign_property" if name == "setproperty" else "bvnrt_set_property"
            kind = self.abc.mn_at(op[0]).get("kind", 7)
            if kind in (0x0F, 0x10, 0x11, 0x12, 0x1B, 0x1C):
                val = pop()
                key, _ = property_name()
                allowed = self.late_namespace(op[0]) if kind == 0x1b else ""
                if allowed:
                    b.call(self.fn("bvnrt_set_scoped", VOID, [I64, I64, I64, PTR, I32]),
                           [pop(), key, val, self.cstr_i8(b, allowed), ir.Constant(I32, int(name == "initproperty"))])
                else:
                    b.call(self.fn(store_name + "_dyn", VOID, [I64, I64, I64]), [pop(), key, val])
            elif kind in (0x0D, 0x0E):
                val = pop(); obj = pop()
                b.call(self.fn(store_name, VOID, [I64, PTR, I64]), [obj, self.cstr_i8(_cur, "@" + self.mn_name(op[0])), val])
            else:
                val = pop(); obj = pop()
                b.call(self.fn(store_name, VOID, [I64, PTR, I64]), [obj, self.cstr_i8(_cur, self.mn_name(op[0])), val])
        elif name == "newobject":
            n = op[0]
            if 2 * n > self._cur_body.max_stack:
                raise CodegenError("object literal exceeds operand stack")
            vals = [pop() for _ in range(2 * n)]
            vals.reverse()
            obj = b.call(self.fn("bvnrt_new_object", I64, [PTR]), [self.cstr_i8(_cur, "Object")])
            for i in range(n):
                b.call(self.fn("bvnrt_set_property_dyn", VOID, [I64, I64, I64]), [obj, vals[2 * i], vals[2 * i + 1]])
            push(obj)
        elif name == "newarray":
            n = op[0]
            if n > self._cur_body.max_stack:
                raise CodegenError("array literal exceeds operand stack")
            vals = [pop() for _ in range(n)]
            vals.reverse()
            arr = b.call(self.fn("bvnrt_new_array", I64, [I32]), [ir.Constant(I32, n)])
            for i, v in enumerate(vals):
                b.call(self.fn("bvnrt_array_set", VOID, [I64, I32, I64]), [arr, ir.Constant(I32, i), v])
            push(arr)
        elif name in ("callproperty", "callpropvoid", "callproplex"):
            argc = op[1]
            pairs = self._pairs.get(ins.offset)
            if pairs:
                ap = alloc_argv(reserve=True)
                self._fill_pairs(b, locals_buf, ap, pairs, ins.offset)
            else:
                args = [pop() for _ in range(argc)]
                args.reverse()
            nm, suffix = property_name()
            base = pop()
            qualified = self.script_member(op[0]) if not suffix else ""
            if qualified:
                glob = b.call(self.fn("bvnrt_get_global", I64, []), [])
                nm = b.select(b.icmp_unsigned("==", base, glob), self.cstr_i8(b, qualified), nm)
            checked_cast = None if pairs else self._prepare_product_cast(b, ins, base, args)
            if ins.offset in self._rest_calls:
                count=self.abc.methods[self._cur_body.method_index].param_count
                forward=self.fn("bvnrt_apply_rest", I64, [I64,I64,I32,PTRI,I32,PTRI])
                res=b.call(forward,[base,args[0],*b.function.args[2:],ir.Constant(I32,count),self._rest_slot])
            else:
                if not pairs:
                    ap = alloc_argv(args)
                if name == "callproplex":
                    # Resolve the property on the holder, but call an unbound
                    # function with null 'this'. A MethodClosure retains its
                    # own receiver. No lookup or invocation may run twice.
                    get = "bvnrt_get_property_dyn" if suffix else "bvnrt_get_property_chain"
                    target = b.call(self.fn(get, I64, [I64, nm.type]), [base, nm])
                    receiver = b.call(self.fn("bvnrt_push_null", I64, []), [])
                    call = self.fn("bvnrt_call_function", I64, [I64, I64, I32, PTRI])
                    res = b.call(call, [target, receiver, ir.Constant(I32, argc), ap])
                else:
                    plan = [] if suffix else self._early_arguments(ins)
                    if plan:
                        failure = b.function.append_basic_block("argument_error")
                        done = b.function.append_basic_block("arguments_done")
                        for position, type_id, kind in plan:
                            dest = b.gep(ap, [ir.Constant(I32, position)])
                            v = b.load(dest)
                            converted = (self._scalar_value(b, v, kind) if kind in self._scalar_types else
                                         self._reference_op(b, v, type_id))
                            b.store(converted, dest)
                            pending = b.call(self.fn("bvnrt_exception_pending", I32, []), [])
                            nxt = b.function.append_basic_block("argument_ok")
                            b.cbranch(b.icmp_signed("!=", pending, ir.Constant(I32, 0)), failure, nxt)
                            b.position_at_end(nxt)
                    method = self.fn("bvnrt_call_method" + suffix, I64, [I64, nm.type, I32, PTRI])
                    res = b.call(method, [base, nm, ir.Constant(I32, argc), ap])
                    if plan:
                        invoked = b.block
                        b.branch(done)
                        b.position_at_end(failure)
                        undefined = b.call(self.fn("bvnrt_push_undefined", I64, []), [])
                        b.branch(done)
                        b.position_at_end(done)
                        result = b.phi(I64)
                        result.add_incoming(res, invoked)
                        result.add_incoming(undefined, failure)
                        res = result
            if name != "callpropvoid":
                self._finish_product_cast(b, ins, checked_cast, res)
                push(res)
        elif name == "callstatic":
            argc = op[1]
            args = [pop() for _ in range(argc)][::-1]
            receiver = pop()
            symbol = self.cstr_i8(b, f"{self.prefix}m{self.method_base + op[0]}")
            push(b.call(self.fn("bvnrt_call_static", I64, [PTR, I64, I32, PTRI]),
                        [symbol, receiver, ir.Constant(I32, argc), alloc_argv(args)]))
        elif name == "call":
            argc = op[0]
            args = [pop() for _ in range(argc)]
            args.reverse()
            receiver = pop()
            fnv = pop()
            ap = alloc_argv(args)
            res = b.call(self.fn("bvnrt_call_function", I64, [I64, I64, I32, PTRI]),
                         [fnv, receiver, ir.Constant(I32, argc), ap])
            push(res)
        elif name == "constructprop":
            argc = op[1]
            args = [pop() for _ in range(argc)]
            args.reverse()
            nm, suffix = property_name()
            base = pop()
            checked_cast = self._prepare_product_cast(b, ins, base, args)
            ap = alloc_argv(args)
            construct = self.fn("bvnrt_construct" + suffix, I64, [I64, nm.type, I32, PTRI])
            result = b.call(construct, [base, nm, ir.Constant(I32, argc), ap])
            self._finish_product_cast(b, ins, checked_cast, result)
            push(result)
        elif name == "constructsuper":
            argc = op[0]
            args = [pop() for _ in range(argc)]
            args.reverse()
            ap = alloc_argv(args)
            # AVM2 consumes the receiver below the constructor arguments.
            this_v = pop()
            _cur.call(self.fn("bvnrt_construct_super", I64, [I64, PTR, I32, PTRI]),
                      [this_v, self.cstr_i8(_cur, decl_cls), ir.Constant(I32, argc), ap])
        elif name == "coerce" and self.mn_name(op[0]) in self._scalar_types:
            value = pop()
            if step:
                self._integer_step(b, step, ins.offset, [value])
            push(self._scalar_value(b, value, self.mn_name(op[0])))
        elif name in ("coerce_s", "coerce_o"):
            push(self._scalar_value(b, pop(), "String" if name == "coerce_s" else "Object"))
        elif name == "coerce":
            if self._is_reference(op[0]):
                push(self._reference_op(b, pop(), op[0]))
        elif name == "coerce_a":
            pass  # an untyped slot retains the original atom, including undefined
        elif name == "convert_o":
            push(b.call(self.fn("bvnrt_convert_object", I64, [I64]), [pop()]))
        elif name in ("istype", "astype"):
            push(self._reference_op(b, pop(), op[0], 1 if name == "istype" else 2))
        elif name == "instanceof":
            ctor = pop()
            val = pop()
            push(b.call(self.fn("bvnrt_instanceof", I64, [I64, I64]), [val, ctor]))
        elif name in ("convert_b", "coerce_b"):
            push(self._scalar_value(b, pop(), "Boolean"))
        elif name in ("convert_i", "coerce_i", "convert_u", "coerce_u"):
            push(self._int_conversion(b, pop(), name.endswith("_u"),
                                      bool(self._hints.integer_operands.get(ins.offset))))
        elif name in ("convert_d", "coerce_d"):
            value = pop()
            if step:
                self._integer_step(b, step, ins.offset, [value])
            push(self._scalar_value(b, value, "Number"))
        elif name == "convert_s":
            push(b.call(self.fn("bvnrt_convert_string", I64, [I64]), [pop()]))
        elif name in ("add", "subtract", "multiply", "divide", "modulo"):
            bv = pop(); av = pop()
            if (name == "add" and ins.offset in self._hints.right_strings
                    and self._hints.guards[ins.offset] & 2):
                # Retain the ordinary dynamic add if a user binding shadows
                # String and the actual value is not a string.
                tag = b.and_(bv, ir.Constant(I64, 0xffff00000000000f))
                is_string = b.icmp_unsigned("==", tag, ir.Constant(I64, BOX | T_STRING))
                original = b.block
                with b.if_then(b.and_(is_string, _can_convert_object(b, av)), likely=False):
                    text = b.call(self.fn("bvnrt_convert_string", I64, [I64]), [av])
                    converted = b.block
                merged = b.phi(I64)
                merged.add_incoming(av, original)
                merged.add_incoming(text, converted)
                av = merged
            if step:
                self._integer_step(b, step, ins.offset, [av, bv])
            if name in ("add", "subtract", "multiply"):
                av = self._widen_integer(b, av)
            f = {"add": "bvnrt_op_add", "subtract": "bvnrt_op_sub", "multiply": "bvnrt_op_mul",
                 "divide": "bvnrt_op_div", "modulo": "bvnrt_op_mod"}[name]
            push(b.call(self.fn(f, I64, [I64, I64]), [av, bv]))
        elif name in ("bitand", "bitor", "bitxor", "lshift", "rshift", "urshift"):
            bv = pop(); av = pop()
            push(self._bit_operation(b, ins, av, bv))
        elif name in ("equals", "strictequals", "lessthan", "greaterthan", "lessequals", "greaterequals"):
            bv = pop(); av = pop()
            f = {"equals": "bvnrt_op_equals", "strictequals": "bvnrt_op_stricteq",
                 "lessthan": "bvnrt_op_lt", "greaterthan": "bvnrt_op_gt",
                 "lessequals": "bvnrt_op_le", "greaterequals": "bvnrt_op_ge"}[name]
            push(self._comparison(b, ins, f, av, bv))
        elif name in ("not", "bitnot", "negate"):
            v = pop()
            f = {"not": "bvnrt_op_not", "bitnot": "bvnrt_op_bnot", "negate": "bvnrt_op_neg"}[name]
            push(b.call(self.fn(f, I64, [I64]), [v]))
        elif name in ("add_i", "subtract_i", "multiply_i", "negate_i"):
            # Perform the arithmetic in i32. LLVM wraps unless nsw/nuw is
            # requested, including products beyond Number's 53-bit precision.
            right = pop()
            known = self._hints.integer_operands.get(ins.offset, 0)
            def int_value(value, bit):
                if known & bit:
                    return self._int_payload(b, value)
                return b.call(self.fn("bvnrt_to_int", I32, [I64]), [value])
            if name == "negate_i":
                raw = b.neg(int_value(right, 1))
            else:
                left = int_value(pop(), 2)
                op_fn = {"add_i": b.add, "subtract_i": b.sub, "multiply_i": b.mul}[name]
                raw = op_fn(left, int_value(right, 1))
            push(self._int_atom(b, raw))
        elif name in ("inclocal", "inclocal_i", "declocal", "declocal_i",
                      "increment", "increment_i", "decrement", "decrement_i"):
            local = "local" in name
            if local:
                ptr = b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, op[0])])
                value = b.load(ptr)
            else:
                value = pop()
            delta = ir.Constant(I32, 1 if name.startswith("inc") else -1)
            push_int = self.fn("bvnrt_push_int", I64, [I32])
            if name.endswith("_i"):
                if ins.offset in self._loop_ops:
                    def slow():
                        raw = b.call(self.fn("bvnrt_to_int", I32, [I64]), [value])
                        return self._int_atom(b, b.add(raw, delta))
                    fast = self._int_atom(b, b.add(self._int_payload(b, value), delta))
                    result = self._guarded_atom(b, fast, self._integer_check(b, value), slow)
                else:
                    raw = b.call(self.fn("bvnrt_to_int", I32, [I64]), [value])
                    result = self._int_atom(b, b.add(raw, delta))
            else:
                # ++ and -- are numeric even for a dynamically typed string.
                number = self._scalar_value(b, value, "Number")
                result = b.call(self.fn("bvnrt_op_add", I64, [I64, I64]), [number, b.call(push_int, [delta])])
            if local:
                return result, ptr
            push(result)
        elif name in ("ifeq", "ifne", "iflt", "ifle", "ifgt", "ifge", "ifnlt", "ifnle", "ifngt", "ifnge",
                      "ifstricteq", "ifstrictne"):
            bv = pop(); av = pop()
            f = {"ifeq": "bvnrt_op_equals", "ifne": "bvnrt_op_ne", "iflt": "bvnrt_op_lt",
                 "ifle": "bvnrt_op_le", "ifgt": "bvnrt_op_gt", "ifge": "bvnrt_op_ge",
                 "ifnlt": "bvnrt_op_lt", "ifnle": "bvnrt_op_le",
                 "ifngt": "bvnrt_op_gt", "ifnge": "bvnrt_op_ge",
                 "ifstricteq": "bvnrt_op_stricteq", "ifstrictne": "bvnrt_op_strictne"}[name]
            res = self._comparison(b, ins, f, av, bv)
            # Every relational runtime helper returns a Boolean atom. Use
            # the payload bit directly. Negated comparisons include NaN.
            mask = b.and_(res, ir.Constant(I64, 16))
            predicate = "==" if name in ("ifnlt", "ifnle", "ifngt", "ifnge") else "!="
            cond = b.icmp_unsigned(predicate, mask, ir.Constant(I64, 0))
            tgt = target_bb(ins.targets[0])
            fall = block_bb.get(ins.offset + ins.size, last_bb)
            return cond, tgt, fall
        elif name in ("iftrue", "iffalse"):
            v = pop()
            t = b.call(self.fn("bvnrt_to_bool", I32, [I64]), [v])
            if name == "iffalse":
                t = b.xor(t, ir.Constant(I32, 1))
            tgt = target_bb(ins.targets[0])
            fall = block_bb.get(ins.offset + ins.size, last_bb)
            b.cbranch(b.icmp_signed("!=", t, ir.Constant(I32, 0)), tgt, fall)
            dead = b.append_basic_block(f"d{ins.offset}")
            b.position_at_end(dead)
        elif name == "jump":
            b.branch(target_bb(ins.targets[0]))
            dead = b.append_basic_block(f"d{ins.offset}")
            b.position_at_end(dead)
        elif name == "returnvoid":
            b.ret(b.call(self.fn("bvnrt_push_undefined", I64, []), []))
            dead = b.append_basic_block(f"d{ins.offset}")
            b.position_at_end(dead)
        elif name == "returnvalue":
            # A typed return need not have an explicit conversion opcode.
            result = pop()
            kind = self.abc.mn_qname(self.abc.methods[self._cur_body.method_index].return_type)
            if kind in self._scalar_types:
                result = self._scalar_value(b, result, kind)
            elif self._is_reference(self.abc.methods[self._cur_body.method_index].return_type):
                result = self._reference_op(b, result, self.abc.methods[self._cur_body.method_index].return_type)
            return result  # emitted by the caller after the exception check
        elif name == "lookupswitch":
            idx = pop()
            idx32 = b.call(self.fn("bvnrt_convert_int", I64, [I64]), [idx])
            idxn = b.call(self.fn("bvnrt_to_i32", I32, [I64]), [idx32])
            # ins.targets: [default_target, case1_target, case2_target, ...]（abc_ir 已按起点换算）
            default_target = ins.targets[0]
            case_targets = ins.targets[1:]
            for ci, tgt_t in enumerate(case_targets):
                nbb = b.append_basic_block(f"lsn{ins.offset}_{ci}")
                c = b.icmp_signed("==", idxn, ir.Constant(I32, ci))
                b.cbranch(c, target_bb(tgt_t), nbb)
                b.position_at_end(nbb)
            b.branch(target_bb(default_target))
            dead = b.append_basic_block(f"d{ins.offset}")
            b.position_at_end(dead)
        elif name == "hasnext2":
            # hasnext2 objReg, indexReg: 栈 push bool；寄存器 objReg/indexReg 原地更新
            obj_reg, idx_reg = op[0], op[1]
            obj = b.load(b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, obj_reg)]))
            idx_atom = b.load(b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, idx_reg)]))
            res = b.call(self.fn("bvnrt_hasnext2", I64, [I64, I64]), [obj, idx_atom])
            # 返回值：pack bool；新 index 通过 bvnrt_hasnext2_state 读回
            new_idx = b.call(self.fn("bvnrt_hasnext2_index", I64, []), [])
            b.store(new_idx, b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, idx_reg)]))
            push(res)
        elif name == "nextvalue":
            # nextvalue obj, index -> value
            idx = pop(); obj = pop()
            push(b.call(self.fn("bvnrt_nextvalue", I64, [I64, I64]), [obj, idx]))
        elif name == "nextname":
            idx = pop(); obj = pop()
            push(b.call(self.fn("bvnrt_nextname", I64, [I64, I64]), [obj, idx]))
        elif name == "hasnext":
            idx = pop(); obj = pop()
            push(b.call(self.fn("bvnrt_hasnext", I64, [I64, I64]), [obj, idx]))
        elif name in ("getslot", "setslot", "getglobalslot", "setglobalslot"):
            reading = name.startswith("get")
            direct = "global" in name
            val = None if reading else pop()
            key = self._global_layout.get(op[0])
            glob = b.call(self.fn("bvnrt_get_global", I64, []), []) if direct or key else None
            obj = glob if direct else pop()
            def ordinary():
                index = ir.Constant(I32, op[0])
                if reading:
                    push(b.call(self.fn("bvnrt_get_slot", I64, [I64, I32]), [obj, index]))
                else:
                    b.call(self.fn("bvnrt_set_slot", VOID, [I64, I32, I64]), [obj, index, val])
            def script_slot():
                nm = self.cstr_i8(b, key)
                if reading:
                    push(b.call(self.fn("bvnrt_get_property_chain", I64, [I64, PTR]), [obj, nm]))
                else:
                    b.call(self.fn("bvnrt_set_property", VOID, [I64, PTR, I64]), [obj, nm, val])
            if not key:
                ordinary()
            elif direct:
                script_slot()
            else:
                # The receiver can also be a local activation or instance
                # carrying the same slot number. It must keep its own storage.
                with b.if_else(b.icmp_unsigned("==", obj, glob)) as (global_case, local_case):
                    with global_case:
                        script_slot()
                    with local_case:
                        ordinary()
        elif name == "newactivation":
            # 激活对象：携带当前方法体 traits 的槽名映射（嵌套闭包按名读取外层局部变量）
            traits = getattr(getattr(self, "_cur_body", None), "traits", None) or []
            fields = [tr for tr in traits if tr.kind in (0, 6) and tr.slot_id]
            slots = [(tr.slot_id, self.abc.mn_name(tr.name)) for tr in fields]
            if any(tr.type_name for tr in fields):
                # Delimit UTF-8 strings by byte length. Local variable names
                # may contain colons, newlines and non-ASCII characters.
                parts = []
                for (idx, key), tr in zip(slots, fields):
                    kind = self._reference_name(tr.type_name)
                    if not 0 < idx < 65536 or "\0" in key or "\0" in kind:
                        raise CodegenError("invalid typed activation field")
                    parts.append(f"{idx}:{len(key.encode('utf8'))}:{len(kind.encode('utf8'))}:{key}{kind}")
                layout = self.cstr_i8(_cur, "".join(parts))
                act = b.call(self.fn("bvnrt_new_typed_activation", I64, [PTR]), [layout])
            elif self.lexicals and slots and all(0<idx<65536 and not any(c in name for c in "\0\n") for idx,name in slots):
                layout = "\n".join(f"{idx}:{name}" for idx,name in slots)
                act = b.call(self.fn("bvnrt_new_activation", I64, [PTR]), [self.cstr_i8(_cur, layout)])
            else:
                act = b.call(self.fn("bvnrt_new_object", I64, [PTR]), [self.cstr_i8(_cur, "Activation")])
                for slot,key in slots:
                    b.call(self.fn("bvnrt_bind_slot_name", VOID, [I64, PTR, I32]),
                           [act, self.cstr_i8(_cur,key), ir.Constant(I32,slot)])
            self._activation = act
            push(act)
        elif name == "newfunction":
            mi = op[0]
            fn_name = f"{self.prefix}m{self.method_base + mi}"
            if scope_stk is not None:
                cnt = b.load(scope_sp)
                arr = b.bitcast(scope_stk, PTRI)
            else:
                cnt = ir.Constant(I32, 0)
                arr = ir.Constant(PTRI, None)
            push(b.call(self.fn("bvnrt_new_closure", I64, [PTR, I32, PTRI]),
                        [self.cstr_i8(_cur, fn_name), cnt, arr]))
        elif name in ("astypelate", "istypelate"):
            typev = pop(); val = pop()
            fname = "bvnrt_op_astype" if name == "astypelate" else "bvnrt_op_istype"
            push(b.call(self.fn(fname, I64, [I64, I64]), [val, typev]))
        elif name == "construct":
            argc = op[0]
            args = [pop() for _ in range(argc)]
            args.reverse()
            fnv = pop()
            ap = alloc_argv(args)
            push(b.call(self.fn("bvnrt_construct_call", I64, [I64, I32, PTRI]),
                        [fnv, ir.Constant(I32, argc), ap]))
        elif name == "applytype":
            argc = op[0]
            types = [pop() for _ in range(argc)]
            types.reverse()
            factory = pop()
            ap = alloc_argv(types)
            push(b.call(self.fn("bvnrt_applytype", I64, [I64, I32, PTRI]),
                        [factory, ir.Constant(I32, argc), ap]))
        elif name == "deleteproperty":
            key, suffix = property_name()
            remove = self.fn("bvnrt_del_property" + suffix, I64, [I64, key.type])
            push(b.call(remove, [pop(), key]))
        elif name == "typeof":
            push(b.call(self.fn("bvnrt_typeof", I64, [I64]), [pop()]))
        elif name == "in":
            obj = pop(); key = pop()
            target = "bvnrt_op_in_integer" if ins.offset in self._hints.integer_membership else "bvnrt_op_in"
            push(b.call(self.fn(target, I64, [I64, I64]), [key, obj]))
        elif name == "getsuper":
            key, suffix = property_name()
            read = self.fn("bvnrt_get_super" + suffix, I64, [I64, PTR, key.type])
            push(b.call(read, [pop(), self.cstr_i8(_cur, decl_cls), key]))
        elif name == "setsuper":
            val = pop()
            key, suffix = property_name()
            write = self.fn("bvnrt_set_super" + suffix, VOID, [I64, PTR, key.type, I64])
            b.call(write, [pop(), self.cstr_i8(_cur, decl_cls), key, val])
        elif name in ("callsupervoid", "callsuper"):
            argc = op[1]
            args = [pop() for _ in range(argc)]
            args.reverse()
            key, suffix = property_name()
            call = self.fn("bvnrt_call_super" + suffix, I64, [I64, PTR, key.type, I32, PTRI])
            res = b.call(call, [pop(), self.cstr_i8(_cur, decl_cls), key, ir.Constant(I32, argc), alloc_argv(args)])
            if name != "callsupervoid":
                push(res)
        elif name == "throw":
            v = pop()
            b.call(self.fn("bvnrt_throw", I64, [I64]), [v])
            # 由外层 MAY_THROW 异常检查分派到 handler / uncaught 返回
        elif name == "newcatch":
            obj = b.call(self.fn("bvnrt_new_object", I64, [PTR]), [self.cstr_i8(_cur, "CatchScope")])
            # AVM2 assigns the handler argument to slot 1. A getlex in
            # the handler can reference its fully qualified binding.
            var = self._cur_body.exceptions[op[0]].get("var")
            if var:
                b.call(self.fn("bvnrt_bind_slot_name", VOID, [I64, PTR, I32]),
                       [obj, self.cstr_i8(_cur, self.mn_name(var)), ir.Constant(I32, 1)])
            push(obj)
        elif name == "newclass":
            # AVM2: newclass 弹出 base class 操作数，压入类对象（由 host 按 abcIndex/classIndex 注册）。
            pop()
            push(b.call(self.fn("bvnrt_get_class", I64, [I32, I32]),
                        [ir.Constant(I32, self.abc_index), ir.Constant(I32, self.class_base + op[0])]))
        elif name == "kill":
            empty = b.call(self.fn("bvnrt_push_undefined", I64, []), [])
            b.store(empty, b.gep(locals_buf, [ir.Constant(I32, 0), ir.Constant(I32, op[0])]))
        else:
            raise CodegenError(f"unsupported opcode {name}@{ins.offset}")
