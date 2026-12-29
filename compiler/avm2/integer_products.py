"""Track when an AS3 integer conversion may use the low word of a product.

AIR can lower int(i*j) directly to a 32-bit multiply when both inputs are
typed integers. That is observable beyond 2**53. The ordinary Number result
can have other users, so narrowing the multiply unconditionally is incorrect.
This plan records a second, optional result, never duplicates an operand and
never re-executes a call. Only paths ending in a typed use are emitted.
"""


class _Form:
    __slots__ = ("hint", "kind", "offset", "inputs")

    def __init__(self, hint, kind, offset=None, inputs=()):
        self.hint, self.kind = hint, kind
        self.offset, self.inputs = offset, inputs


def base_hint(value):
    return value.hint if isinstance(value, _Form) else value


def _product(value):
    return isinstance(value, _Form) and value.kind == "product"


def _integer(value):
    return value == "integer" or (isinstance(value, _Form) and value.kind == "integer")


class IntegerProducts:
    _binary = {"bitand", "bitor", "bitxor", "lshift", "rshift", "urshift",
               "multiply_i", "add_i", "subtract_i"}
    _unary = {"convert_i", "coerce_i", "convert_u", "coerce_u", "bitnot",
              "increment_i", "decrement_i", "negate_i", "lookupswitch"}

    def __init__(self, abc, calls, body, protected, owner, lexical):
        self.static = ("receiver", owner[1], True) if owner and lexical else None
        self.can_capture = lexical and not owner
        self.method_index = body.method_index
        method = abc.methods[body.method_index]
        self.activation = _Form(None, "activation")
        self.activation_index = None
        self.local_names = {abc.mn_qname(t.name) for t in body.traits}
        self.integer_slots = {t.slot_id for t in body.traits if t.kind in (0, 6)
                              and t.slot_id and abc.mn_qname(t.type_name) in ("int", "uint")}
        self.reads = set()
        self.abc, self.calls = abc, calls
        self.result = abc.mn_qname(method.return_type)
        self.protected = protected
        self.steps = {}
        self.consumers = {}
        self.casts = {}

    def typed(self, hint, idx):
        if not idx:
            return hint
        name = self.abc.mn_at(idx)
        if name.get("kind") == 0x1d and len(name.get("params", ())) == 1 and (
                self.abc.mn_qname(name["qname"]) in ("Vector", "__AS3__.vec:Vector")
                and self.abc.mn_qname(name["params"][0]) in ("int", "uint")):
            return _Form(hint, "vector")
        return hint

    def use(self, at, position, value):
        if not _product(value):
            return
        self.consumers.setdefault(at, {})[position] = value.offset
        # A chain of Number casts may be arbitrarily deep in generated ABC.
        todo = [value]
        while todo:
            node = todo.pop()
            if node.offset in self.steps:
                continue
            self.steps[node.offset] = tuple(v.offset if isinstance(v, _Form) else None
                                            for v in node.inputs)
            todo.extend(v for v in node.inputs if isinstance(v, _Form))

    def member_type(self, receiver, idx, access):
        allowed = {"read": (0, 2, 6), "write": (0, 3, 6), "call": (1,)}
        candidates = [m for m in self.calls.members(receiver, idx) if m.kind in allowed[access]]
        if len(candidates) != 1:
            return ""
        trait = candidates[0]
        if trait.kind in (0, 6):
            return self.abc.mn_qname(trait.type_name)
        method = self.abc.methods[trait.method_index]
        if trait.kind == 3:
            return self.abc.mn_qname(method.param_types[0]) if method.param_types else ""
        return self.abc.mn_qname(method.return_type)

    def read(self, at, hint):
        # The receiver's static type identifies an int/uint slot, getter
        # or return type. Verify its actual tag when reusing the low word.
        self.reads.add(at)
        return _Form(hint, "integer", at)

    def start(self, depth):
        self.locals = {}
        self.scope = [None] * depth
        if self.activation_index is not None and self.activation_index < depth:
            self.scope[self.activation_index] = self.activation

    def visit(self, ins, args, hint):
        name, at = ins.name, ins.offset
        if name == "newactivation":
            return self.activation
        if name in ("pushscope", "pushwith"):
            if args[0] is self.activation:
                self.activation_index = len(self.scope)
            self.scope.append(args[0] if name == "pushscope" else None)
        elif name == "popscope":
            self.scope.pop()
        elif name == "getscopeobject" and self.scope[ins.operands[0]] is self.activation:
            return self.activation
        elif (name in ("getslot", "setslot") and args[0] is self.activation
              and ins.operands[0] in self.integer_slots):
            if name == "getslot":
                return self.read(at, hint)
            self.use(at, 1, args[-1])
        elif name == "getlex" and not self.static and self.can_capture:
            key = self.abc.mn_qname(ins.operands[0])
            if key not in self.local_names and key in self.calls.captured_integers(self.method_index):
                return self.read(at, hint)
        if name.startswith(("getlocal", "setlocal")):
            idx = ins.operands[0] if ins.operands else int(name[-1])
            if name.startswith("set"):
                self.locals[idx] = args[0]
            else:
                value = self.locals.get(idx)
                if isinstance(value, _Form) or value == "integer":
                    return value
        elif name in ("kill", "inclocal", "declocal", "inclocal_i", "declocal_i"):
            self.locals.pop(ins.operands[0], None)
        elif name == "hasnext2":
            for idx in ins.operands:
                self.locals.pop(idx, None)
        if name == "getproperty":
            if ((isinstance(args[0], _Form) and args[0].kind == "vector"
                 and self.abc.mn_at(ins.operands[0]).get("kind") == 0x1b and _integer(args[-1]))
                    or self.member_type(base_hint(args[0]), ins.operands[0], "read") in ("int", "uint")):
                return self.read(at, hint)
        elif name == "getlex" and self.static:
            if self.member_type(self.static, ins.operands[0], "read") in ("int", "uint"):
                return self.read(at, hint)
        if name == "multiply" and all(_integer(v) for v in args):
            return _Form(hint, "product", at, args)
        if name in self._binary:
            self.use(at, 1, args[-1])
            self.use(at, 2, args[-2])
        elif name in self._unary or (name == "returnvalue" and self.result in ("int", "uint")):
            self.use(at, 1, args[-1])
        elif name in ("convert_d", "coerce_d", "coerce"):
            if name == "coerce":
                kind = self.abc.mn_qname(ins.operands[0])
                if kind in ("int", "uint"):
                    self.use(at, 1, args[-1])
                    return "integer"
                if kind != "Number":
                    return self.typed(hint, ins.operands[0])
            if _product(args[0]) or _integer(args[0]):
                return _Form(hint, "product" if _product(args[0]) else "integer", at, args)
        elif name in ("findpropstrict", "findproperty"):
            if self.abc.mn_qname(ins.operands[0]) in ("Number", "int", "uint"):
                return _Form(hint, "scalar")
            if self.static and self.member_type(self.static, ins.operands[0], "write") in ("int", "uint"):
                return _Form(hint, "static")
        elif name in ("callproperty", "callpropvoid", "constructprop"):
            idx, count = ins.operands
            if len(args) != count + 1:
                return hint
            receiver = args[0]
            if isinstance(receiver, _Form) and receiver.kind == "scalar" and count == 1:
                kind = self.abc.mn_qname(idx)
                value = args[1]
                if kind in ("int", "uint"):
                    if _product(value):
                        self.use(at, 1, value)
                        self.casts[at] = kind
                    return _Form(hint, "integer", at)
                if kind == "Number" and (_product(value) or _integer(value)):
                    return _Form(hint, "product" if _product(value) else "integer", at, [value])
            if name != "constructprop" and any(_product(v) for v in args[1:]):
                params = self.calls.formal_types(base_hint(receiver), idx, count)
                for i, type_id in enumerate(params):
                    if self.abc.mn_qname(type_id) in ("int", "uint"):
                        self.use(at, count-i, args[i+1])
            if name == "callproperty" and self.member_type(base_hint(receiver), idx, "call") in ("int", "uint"):
                return self.read(at, hint)
        elif name in ("setproperty", "initproperty") and _product(args[-1]):
            obj = args[0]
            if (isinstance(obj, _Form) and obj.kind == "vector" and len(args) == 3
                    and self.abc.mn_at(ins.operands[0]).get("kind") == 0x1b
                    and _integer(args[1])):
                self.use(at, 1, args[-1])
            elif len(args) == 2:
                receiver = self.static if isinstance(obj, _Form) and obj.kind == "static" else base_hint(obj)
                if self.member_type(receiver, ins.operands[0], "write") in ("int", "uint"):
                    self.use(at, 1, args[-1])
        # An untyped coercion, an arithmetic expression (including adding
        # zero), a call through * and a read from a Number field all lose
        # the original product. Keep its ordinary, rounded double instead.
        return hint
