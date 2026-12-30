"""ABC 方法体 -> 指令流 + 基本块 CFG（编译器 IR 的入口层）。

只做指令解码、跳转目标解析、基本块切分。类型语义/SSA 留给后续阶段。
"""

from __future__ import annotations

import struct
from dataclasses import dataclass, field
from typing import Any

from compiler.avm2.abc_parser import AbcFile, MethodBody, MethodInfo
from compiler.avm2.opcodes import OPCODES

# 有 24-bit 有符号跳转偏移的 opcode 区间（avmplus AvmCore::readOperands）
BRANCH_MIN = 0x0C  # OP_ifnlt
BRANCH_MAX = 0x1B  # OP_lookupswitch

POP = 0x29
PUSHBYTE = 0x24
PUSH_SHORT = 0x25
DEBUG = 0xEF
DEBUGFILE = 0xF1
DEBUGLINE = 0xF2
LOOKUPSWITCH = 0x1B
JUMP = 0x10

# 带第二个 u30 操作数的 opcode（opcodes.tbl 中 operandCount==2 的普通指令）
TWO_OPERAND = {
    0x05,  # setsuper 1? actually 1; keep table below accurate instead
}


@dataclass
class Instruction:
    offset: int
    opcode: int
    name: str
    operands: list[int] = field(default_factory=list)
    size: int = 0
    # 解析后的跳转目标（绝对字节偏移）
    targets: list[int] = field(default_factory=list)


@dataclass
class BasicBlock:
    start: int
    end: int
    instrs: list[Instruction] = field(default_factory=list)
    succ: list[int] = field(default_factory=list)
    # 是否以终止指令（return/throw/jump）结束
    terminal: bool = False


@dataclass
class MethodIR:
    method_index: int  # ABC MethodInfo 索引（0-based，和 method_bodies 对应）
    name: str = ""
    params: int = 0
    locals: int = 0
    max_stack: int = 0
    code_size: int = 0
    instructions: list[Instruction] = field(default_factory=list)
    blocks: dict[int, BasicBlock] = field(default_factory=dict)
    errors: list[str] = field(default_factory=list)


def _read_u30(code: bytes, p: int) -> tuple[int, int]:
    result = 0
    shift = 0
    while True:
        if p >= len(code):
            raise ValueError("u30 past end")
        b = code[p]
        p += 1
        result |= (b & 0x7F) << shift
        if not (b & 0x80):
            return result, p
        shift += 7
        if shift > 35:
            raise ValueError("u30 too long")


def _read_s24(code: bytes, p: int) -> int:
    if p + 3 > len(code):
        raise ValueError("s24 past end")
    v = code[p] | (code[p + 1] << 8) | (code[p + 2] << 16)
    if v & 0x800000:
        v -= 0x1000000
    return v


def decode_method(code: bytes) -> list[Instruction]:
    """按 avmplus readOperands 规则解码整段方法字节码。"""
    out: list[Instruction] = []
    p = 0
    while p < len(code):
        start = p
        op = code[p]
        p += 1
        name, opcount, _stack = OPCODES.get(op, (None, -1, 0))
        if name is None:
            # 未使用/禁用 opcode；按 1 字节跳过，后续校验会看到
            out.append(Instruction(start, op, f"UNUSED_{op:#x}", [], 1))
            continue
        operands: list[int] = []
        branch_imm: int | None = None
        try:
            if op == 0x65:  # getscopeobject has a u8 operand, even for indices >= 128.
                if p >= len(code):
                    raise ValueError("getscopeobject past end")
                operands.append(code[p])
                p += 1
            elif op == PUSHBYTE:
                # pushbyte: 1 字节有符号立即数（不是 u30）
                if p >= len(code):
                    raise ValueError("pushbyte past end")
                v = code[p]
                p += 1
                operands.append(v - 256 if v >= 128 else v)
            elif op == PUSH_SHORT:
                # The encoded value may be a sign-extended U32. Only the
                # signed low half is pushed. Keep disassembly, verification,
                # addFrameScript pairing and LLVM lowering on the same value.
                v, p = _read_u30(code, p)
                operands.append(((v + 0x8000) & 0xffff) - 0x8000)
            elif op == DEBUG:
                # debug: u8 type + u30 index + u8 reg + u30 name?? 按 avmplus readOperands:
                # debug 的第一个操作数是 byte（--op_count + pc++），然后 u30（imm32），再 byte，再 u30（imm32b）
                if p < len(code):
                    operands.append(code[p]); p += 1
                v, p = _read_u30(code, p); operands.append(v)
                if p < len(code):
                    operands.append(code[p]); p += 1
                v, p = _read_u30(code, p); operands.append(v)
            elif BRANCH_MIN <= op <= BRANCH_MAX:
                # 有符号 24 位偏移（相对 opcode 起始？avmplus 以 opcode 后的 pc 为基准的绝对 off，
                # 这里记录为相对该指令起始的偏移，偏移基准是 opcode 起始）
                imm = _read_s24(code, p)
                p += 3
                operands.append(imm)
                if op == LOOKUPSWITCH:
                    maxindex, p = _read_u30(code, p)
                    operands.append(maxindex)
                    # 默认目标 + (maxindex+1) 个 case 目标，各 3 字节
                    for _ in range(maxindex + 1):
                        t = _read_s24(code, p)
                        p += 3
                        operands.append(t)
                else:
                    branch_imm = imm
            else:
                for _ in range(max(0, opcount)):
                    v, p = _read_u30(code, p)
                    operands.append(v)
        except ValueError as e:
            out.append(Instruction(start, op, name or f"{op:#04x}", operands, len(code) - start, []))
            break
        ins = Instruction(start, op, name or f"{op:#04x}", operands, p - start)
        if branch_imm is not None:
            # AVM2 规范：分支偏移相对“指令末尾”（下一条指令起始）。
            # 实测 mxmlc 输出：iftrue@5 长 4，imm=1 -> 目标 10（getlocal0）。
            ins.targets = [start + ins.size + branch_imm]
        elif op == LOOKUPSWITCH and len(operands) >= 2:
            # operands[0] = default 偏移, operands[1] = maxindex, operands[2..]=case 偏移
            # 实测（GameCtrl）：lookupswitch 的偏移相对指令起点（start），
            # 而条件跳转/jump 相对指令末尾。两者不同，必须分开处理。
            base = start
            ins.targets = [base + operands[0]] + [base + t for t in operands[2:]]
        out.append(ins)
    return out


def build_cfg(instrs: list[Instruction], handlers=()) -> dict[int, BasicBlock]:
    """按跳转目标切分基本块，并连边。"""
    if not instrs:
        return {}
    leaders = {0, *handlers}
    for ins in instrs:
        for t in ins.targets:
            if 0 <= t < instrs[-1].offset + instrs[-1].size:
                leaders.add(t)
        if ins.name in ("jump", "lookupswitch") or ins.name.startswith("if") or ins.name in ("returnvoid", "returnvalue", "throw"):
            nxt = ins.offset + ins.size
            if nxt < instrs[-1].offset + instrs[-1].size:
                leaders.add(nxt)
    # A branch in dead code can point inside an otherwise valid operand.
    # Keep the edge for validation, but never split a live instruction.
    if len(leaders) > 1:
        leaders.intersection_update(ins.offset for ins in instrs)
    leader_list = sorted(leaders)
    blocks: dict[int, BasicBlock] = {}
    for i, start in enumerate(leader_list):
        end = leader_list[i + 1] if i + 1 < len(leader_list) else instrs[-1].offset + instrs[-1].size
        blocks[start] = BasicBlock(start, end)
    owner = blocks[0]
    for ins in instrs:
        owner = blocks.get(ins.offset, owner)
        owner.instrs.append(ins)
    for b in blocks.values():
        if not b.instrs:
            continue
        last = b.instrs[-1]
        if last.name == "returnvoid" or last.name == "returnvalue" or last.name == "throw":
            b.terminal = True
            continue
        if last.name == "jump":
            if last.targets:
                b.succ.append(last.targets[0])
            b.terminal = True
        elif last.name == "lookupswitch":
            b.succ.extend(dict.fromkeys(last.targets))
            b.terminal = True
        elif last.name.startswith("if"):
            for t in last.targets:
                if t not in b.succ:
                    b.succ.append(t)
            nxt = last.offset + last.size
            if nxt in blocks and nxt not in b.succ:
                b.succ.append(nxt)
        else:
            nxt = last.offset + last.size
            if nxt in blocks:
                b.succ.append(nxt)
    return blocks


def build_method_ir(abc: AbcFile, body: MethodBody) -> MethodIR:
    mi: MethodInfo | None = abc.methods[body.method_index] if 0 <= body.method_index < len(abc.methods) else None
    ir = MethodIR(method_index=body.method_index,
                  name=abc.str_at(mi.name) if mi else "",
                  params=mi.param_count if mi else 0,
                  locals=body.local_count,
                  max_stack=body.max_stack,
                  code_size=len(body.code))
    try:
        ir.instructions = decode_method(body.code)
        ir.blocks = build_cfg(ir.instructions, (e["target"] for e in body.exceptions))
    except Exception as e:  # noqa: BLE001
        ir.errors.append(str(e))
    return ir


def build_script_ir(abc: AbcFile, script_index: int) -> MethodIR | None:
    """构建某段 ABC 里第 script_index 个脚本的 init 方法的 IR。"""
    if not (0 <= script_index < len(abc.scripts)):
        return None
    script = abc.scripts[script_index]
    body = None
    for b in abc.method_bodies:
        if b.method_index == script.init_method:
            body = b
            break
    if body is None:
        return None
    return build_method_ir(abc, body)


if __name__ == "__main__":
    import sys
    from compiler.avm2.abc_parser import iter_swf_abc, parse_abc

    path = sys.argv[1] if len(sys.argv) > 1 else "reference/OpenBleachVsNaruto/FighterTester_ORG.swf"
    if path.endswith(".json"):
        import json
        ir_dump = json.load(open(path, encoding="utf-8"))
        print("loaded", len(ir_dump))
        raise SystemExit(0)
    raw = open(path, "rb").read()
    blocks = iter_swf_abc(raw)
    total_ins = 0
    total_blocks = 0
    total_errors = 0
    for name, abc_bytes in blocks:
        abc = parse_abc(abc_bytes)
        for body in abc.method_bodies:
            ir = build_method_ir(abc, body)
            total_ins += len(ir.instructions)
            total_blocks += len(ir.blocks)
            total_errors += len(ir.errors)
        try:
            init_ir = build_script_ir(abc, 0)
        except Exception:
            pass
    print(f"blocks={len(blocks)} instructions={total_ins} basic_blocks={total_blocks} decode_errors={total_errors}")
