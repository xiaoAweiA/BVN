"""ASX 新语言前端（最小可行版）。

ASX 是保留 AS3 风格的静态类型、面向游戏的新语言；本文件只实现第一版：
  - class 声明（可继承 Fighter/基础名）
  - action <id> { field: value; ... }  动作声明（语言级结构，不是函数调用）
  - 数值/布尔/字符串字面量

前端把 ASX 编译为“动作注册表”数据结构；与旧 AS3 代码经过
ABC -> IR -> LLVM 执行后得到的注册结果做逐字段比对。

语法示例：
    class IchigoNormal : Fighter {
        action k1 {
            power: 40;
            hitType: 1;
            hitx: 3;
            hity: 0;
            hurtTime: 300;
            hurtType: 0;
            isBreakDef: false;
        }
    }
"""

from __future__ import annotations

import re
import sys
from dataclasses import dataclass, field
from typing import Any


class AsxError(Exception):
    pass


# ---- 词法 --------------------------------------------------------------------

TOKEN_RE = re.compile(
    r"""
    (?P<ws>\s+)
  | (?P<comment>//[^\n]*)
  | (?P<number>-?\d+(?:\.\d+)?)
  | (?P<string>"(?:\\.|[^"\\])*")
  | (?P<ident>[A-Za-z_$][A-Za-z0-9_$]*)
  | (?P<punct>[{}:;(),.<>=])
    """,
    re.VERBOSE,
)


def tokenize(src: str) -> list[tuple[str, str]]:
    out = []
    pos = 0
    while pos < len(src):
        m = TOKEN_RE.match(src, pos)
        if not m:
            raise AsxError(f"unexpected char at {pos}: {src[pos:pos+20]!r}")
        pos = m.end()
        kind = m.lastgroup
        text = m.group(kind)
        if kind in ("ws", "comment"):
            continue
        out.append((kind, text))
    out.append(("eof", ""))
    return out


# ---- 数据模型 ----------------------------------------------------------------

@dataclass
class ActionDecl:
    id: str
    fields: dict[str, Any] = field(default_factory=dict)


@dataclass
class ClassDecl:
    name: str
    base: str | None = None
    actions: list[ActionDecl] = field(default_factory=list)


# ---- 解析 --------------------------------------------------------------------

class Parser:
    def __init__(self, tokens: list[tuple[str, str]]):
        self.t = tokens
        self.i = 0

    def peek(self, k=0):
        return self.t[min(self.i + k, len(self.t) - 1)]

    def next(self):
        tok = self.t[self.i]
        self.i += 1
        return tok

    def expect(self, kind: str, text: str | None = None):
        tk, tv = self.next()
        if tk != kind or (text is not None and tv != text):
            raise AsxError(f"expected {kind} {text or ''}, got {tk} {tv!r}")
        return tv

    def parse(self) -> list[ClassDecl]:
        classes = []
        while self.peek()[0] != "eof":
            classes.append(self.parse_class())
        return classes

    def parse_class(self) -> ClassDecl:
        self.expect("ident", "class")
        name = self.expect("ident")
        base = None
        if self.peek() == ("punct", ":"):
            self.next()
            base = self.expect("ident")
        self.expect("punct", "{")
        actions = []
        while self.peek() != ("punct", "}"):
            kw = self.peek()[1]
            if kw == "action":
                actions.append(self.parse_action())
            elif kw == "float" or kw == "int" or kw == "var":
                # 简化：跳过普通字段声明 var name : type = literal;
                self.next()
                nm = self.expect("ident")
                if self.peek() == ("punct", ":"):
                    self.next(); self.expect("ident")
                if self.peek()[0] == "punct" and self.peek()[1] == "=":
                    self.next(); self.parse_value();
                self.expect("punct", ";")
            else:
                raise AsxError(f"unexpected token in class {name}: {self.peek()}")
        self.expect("punct", "}")
        return ClassDecl(name=name, base=base, actions=actions)

    def parse_action(self) -> ActionDecl:
        self.expect("ident", "action")
        aid = self.expect("ident")
        self.expect("punct", "{")
        fields: dict[str, Any] = {}
        while self.peek() != ("punct", "}"):
            key = self.expect("ident")
            self.expect("punct", ":")
            fields[key] = self.parse_value()
            if self.peek() == ("punct", ";"):
                self.next()
            elif self.peek() != ("punct", "}"):
                raise AsxError(f"expected ; or }} after field {key}")
        self.expect("punct", "}")
        return ActionDecl(id=aid, fields=fields)

    def parse_value(self):
        tk, tv = self.next()
        if tk == "number":
            return float(tv) if "." in tv else int(tv)
        if tk == "string":
            return bytes(tv[1:-1], "utf-8").decode("unicode_escape")
        if tk == "ident":
            if tv == "true":
                return True
            if tv == "false":
                return False
            if tv == "null":
                return None
            return tv
        raise AsxError(f"unexpected value token: {tk} {tv!r}")


def parse_asx(src: str) -> list[ClassDecl]:
    return Parser(tokenize(src)).parse()


# ---- 代码生成（注册表） -------------------------------------------------------

def compile_actions(classes: list[ClassDecl]) -> dict[str, dict[str, dict[str, Any]]]:
    """编译为 {ClassName: {actionId: {field: value}}}（与 AS3 defineAction 的注册语义一致）。"""
    out: dict[str, dict[str, dict[str, Any]]] = {}
    for cls in classes:
        table: dict[str, dict[str, Any]] = {}
        for act in cls.actions:
            table[act.id] = dict(act.fields)
        out[cls.name] = table
    return out


if __name__ == "__main__":
    src = open(sys.argv[1], encoding="utf-8").read() if len(sys.argv) > 1 else ""
    classes = parse_asx(src)
    for c in classes:
        print(f"class {c.name} extends {c.base}: {len(c.actions)} action(s)")
        for a in c.actions:
            print("  action", a.id, a.fields)
