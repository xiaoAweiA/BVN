"""Resolve lexicals that cannot be shadowed in a plain ABC method.

The host lays out inherited slots in superclass order. Unknown external
superclasses, closures, with-scopes and exception paths keep normal lookup.
"""

HOST_BASES = frozenset({
    "", "Object", "flash.events:EventDispatcher", "flash.events:Event",
    "flash.display:Sprite", "flash.display:Bitmap", "flash.display:MovieClip",
    "flash.media:Sound", "flash.utils:ByteArray",
})


class Lexicals:
    def __init__(self, abc, names=None):
        if names is None:
            from compiler.avm2.member_names import member_names
            names = member_names(abc)
        self.names = names
        self.abc = abc
        self.owners = {}
        self.slot_reads = {}
        self.direct_fields = {}
        self.layouts = {}
        self.classes = {abc.mn_qname(i.name) for i in abc.instances if i}
        for j, inst in enumerate(abc.instances):
            if not inst or inst.flags & 4:
                continue
            name = abc.mn_qname(inst.name)
            base = abc.mn_qname(inst.super_name)
            parent = self.layouts.get(base, (0, {}) if base in HOST_BASES else None)
            slots = {}
            if parent is not None:
                offset, inherited = parent
                slots = dict(inherited)
                last = offset
                for tr in inst.traits:
                    if tr.kind in (0, 6) and tr.slot_id > 0:
                        key = names.get(tr.name) or abc.mn_qname(tr.name)
                        slots[key] = ("self", offset + tr.slot_id)
                        last = max(last, offset + tr.slot_id)
                self.layouts[name] = (last, slots)
            # mxmlc emits a namespace set for an ordinary field reference.
            # Fold that set only on a sealed final class with no inherited
            # user traits and exactly one declaration of this name.
            direct = {}
            if (inst.flags & 3) == 3 and base == "Object":
                for tr in inst.traits:
                    mn = abc.mn_at(tr.name)
                    key = abc.mn_name(tr.name)
                    if key in direct or mn["kind"] != 7 or tr.kind not in (0, 6) or not tr.slot_id:
                        direct[key] = None
                    else:
                        direct[key] = mn["ns"], tr.slot_id
            static = abc.classes[j]
            class_slots = {(names.get(t.name) or abc.mn_qname(t.name)): ("class", t.slot_id)
                           for t in static.traits if t.kind in (0, 6) and t.slot_id > 0}
            for info, values, receiver in ((inst, slots, "self"), (static, class_slots, "class")):
                values = dict(values)
                # findpropstrict needs the holder, not a bound method. Keep
                # the subsequent call virtual so overrides still dispatch.
                for trait in info.traits:
                    if trait.kind in (1,2,3):
                        values.setdefault(names.get(trait.name) or abc.mn_qname(trait.name), (receiver, None))
                for index in [info.init_method] + [t.method_index for t in info.traits if t.kind in (1, 2, 3)]:
                    if index in self.owners:
                        self.owners[index] = None  # shared body, unknown receiver
                    else:
                        self.owners[index] = values
                        if info is inst and index != inst.init_method and direct:
                            self.direct_fields[index] = direct

    def plan(self, body, method):
        owned = self.owners.get(body.method_index)
        if owned is None or body.exceptions:
            return {}
        code = [i for s in sorted(method.blocks) for i in method.blocks[s].instrs
                if i.name not in ("debugline", "debugfile", "debug", "nop", "label")]
        if [i.name for i in code[:2]] != ["getlocal0", "pushscope"]:
            return {}
        start = 2
        # An activation created in this prologue dominates the entire body.
        # Later getlex reads may access the same mutable slots as a closure.
        if [i.name for i in code[2:6]] in (["newactivation","dup","setlocal3","pushscope"],
                                          ["newactivation","dup","setlocal","pushscope"]):
            start = 6
            owned = dict(owned)
            for t in body.traits:
                if t.kind not in (0,6) or not t.slot_id:
                    return {}
                owned[self.abc.mn_qname(t.name)] = ("activation",t.slot_id)
        if any(i.name in {"pushscope", "popscope", "pushwith", "newactivation", "newcatch"}
               for i in code[start:]):
            return {}
        result = {}
        for ins in code[start:]:
            if ins.name not in ("getlex", "findpropstrict", "findproperty"):
                continue
            if self.abc.mn_at(ins.operands[0])["kind"] in (0x0F, 0x10, 0x11, 0x12, 0x1B, 0x1C):
                continue  # Resolving a runtime name consumes operands.
            name = self.names.get(ins.operands[0]) or self.abc.mn_qname(ins.operands[0])
            if name in owned:
                if ins.name!="getlex" or owned[name][1] is not None:
                    result[ins.offset] = owned[name]
            elif ins.name == "getlex" and name in self.classes and ":" in name:
                result[ins.offset] = ("type", name)
        # Optional dispatch hint. Only advertise a verified, unbranched
        # read of an instance slot that codegen itself has linked. A caller
        # still resolves the virtual member and validates the current value.
        # ASC emits either getlex or an explicit load of this followed by
        # getproperty. Require a fixed name and the declaration's namespace.
        shape = [i.name for i in code]
        owner, slot = None, None
        if shape == ["getlocal0", "pushscope", "getlex", "returnvalue"]:
            owner, slot = result.get(code[2].offset, (None, None))
        elif shape == ["getlocal0", "pushscope", "getlocal0", "getproperty", "returnvalue"]:
            field = code[3].operands[0]
            mn = self.abc.mn_at(field)
            if mn["kind"] in (7, 9):
                fields = self.direct_fields.get(body.method_index)
                found = fields and fields.get(self.abc.mn_name(field))
                if found:
                    ns, index = found
                    if (mn["ns"] == ns if mn["kind"] == 7 else ns in self.abc.ns_sets[mn["ns_set"]]):
                        owner, slot = "self", index
        if owner == "self" and slot and 0 < slot <= 65535:
            mi = self.abc.methods[body.method_index]
            kind = self.abc.mn_qname(mi.return_type) if mi.return_type else "*"
            if (mi.param_count == 0 and not mi.flags & 0x0f and
                    kind in ("*", "int", "uint", "Boolean", "Number", "String", "Object")):
                self.slot_reads[body.method_index] = slot, kind
        return result

    def forwarded_rest(self, body, method, mi):
        """Only materialize a rest Array if an apply target can observe it."""
        if not mi.flags & 4 or body.exceptions:
            return set()
        rest = mi.param_count + 1
        calls = set()
        for block in method.blocks.values():
            code = block.instrs
            for i,ins in enumerate(code):
                name,op = ins.name,ins.operands
                # Reject mutation and all implicit or aliased local uses.
                if name=="hasnext2" and rest in op:
                    return set()
                if name in ("kill","inclocal","inclocal_i","declocal","declocal_i") and op[0]==rest:
                    return set()
                if not name.startswith(("getlocal","setlocal")):
                    continue
                index = op[0] if op else int(name[-1])
                if index!=rest:
                    continue
                if name.startswith("set") or i+1>=len(code):
                    return set()
                use=code[i+1]
                if (use.name not in ("callproperty","callpropvoid") or use.operands[1]!=2 or
                    self.abc.mn_qname(use.operands[0])!="http://adobe.com/AS3/2006/builtin:apply"):
                    return set()
                calls.add(use.offset)
        return calls

    def label_query(self, body, method, mi):
        """Recognize an exact side-effect-free for-each over FrameLabel.name.

        If any bytecode, property, branch or type differs, emit only the
        general path. At runtime the getter identity and key are guarded too.
        """
        if (body.exceptions or mi.param_count!=2 or mi.flags & 0x0f or
            [self.abc.mn_qname(t) for t in mi.param_types]!=["flash.display:MovieClip","String"]):
            return False
        code = [ins for start in sorted(method.blocks) for ins in method.blocks[start].instrs]
        ops = ("getlocal0 pushscope getlocal1 getproperty coerce setlocal3 pushbyte setlocal "
               "getlocal3 setlocal jump label getlocal getlocal nextvalue coerce dup setlocal "
               "getproperty getlocal2 ifne pushtrue returnvalue hasnext2 iftrue pushfalse returnvalue")
        if [x.name for x in code]!=ops.split():
            return False
        if [self.abc.mn_qname(code[i].operands[0]) for i in [3,4,15,18]]!=[
                "currentLabels","Array","flash.display:FrameLabel","name"]:
            return False
        if [code[i].operands for i in [6,7,9,12,13,17,23]]!=[[0],[6],[5],[5],[6],[4],[5,6]]:
            return False
        return all(code[i].targets==[code[j].offset] for i,j in ((10,23),(20,23),(24,11)))
