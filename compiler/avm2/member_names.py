"""Member identities shared by the ABC linker and the LLVM property sites.

The old host API looks up ordinary names by their local spelling. Preserve
those names unless an explicit URI or a private shadow requires a distinct
storage key. Hex-encoding prevents the legacy ".:/" tail fallback from
discarding an explicit namespace, including a URI containing a colon.
"""
from __future__ import annotations


BUILTIN = "http://adobe.com/AS3/2006/builtin"
MEMBER_NAMESPACES = 1


def uri_key(uri: str, name: str) -> str:
    return "\x1fN" + uri.encode("utf-8").hex() + "\x1f" + name


def member_names(abc) -> dict[int, str]:
    """Return storage and reference keys only for affected multiname indices."""
    owners = {}
    bases = {}
    named = {}
    custom = {}
    private = {}
    for i, inst in enumerate(abc.instances):
        if not inst or inst.flags & 4:
            continue  # interface calls dispatch to public implementations
        owner = abc.mn_qname(inst.name)
        bases[owner] = abc.mn_qname(inst.super_name)
        local = owners[owner] = {}
        for info in (inst, abc.classes[i]):
            for tr in info.traits:
                if tr.kind not in (0, 1, 2, 3, 6):
                    continue
                ns = abc.mn_at(tr.name).get("ns", 0)
                kind, idx = abc.namespaces[ns]
                name = abc.mn_name(tr.name)
                if kind in (8, 0x19):
                    uri = abc.str_at(idx)
                    if uri and uri != BUILTIN:
                        custom[ns, name] = uri_key(uri, name)
                        continue
                if info is inst:
                    local.setdefault(name, set()).add(ns)
                    if kind == 5:
                        private[ns, name] = owner

    # Two private namespaces with an empty URI still refer to different
    # storage. Rename only the private entries that actually shadow a name.
    def split(owner, ns, name):
        if (ns, name) in private:
            named[ns, name] = "\x1fP" + owner.encode("utf-8").hex() + "\x1f" + name

    if private:
        for owner, fields in owners.items():
            base = owner
            visited = set()
            while base in owners and base not in visited:
                visited.add(base)
                for name in fields.keys() & owners[base].keys():
                    own, inherited = fields[name], owners[base][name]
                    if own == inherited and len(own) == 1:
                        continue
                    for ns in own:
                        split(owner, ns, name)
                    for ns in inherited:
                        split(base, ns, name)
                base = bases.get(base)
    named.update(custom)
    if not named:
        return {}

    result = {}
    for i, mn in enumerate(abc.multinames):
        if not mn or not mn.get("name"):
            continue
        name = abc.mn_name(i)
        if mn["kind"] == 7:
            key = named.get((mn["ns"], name))
            if key:
                result[i] = key
        elif mn["kind"] == 9:
            ns_set = abc.ns_sets[mn["ns_set"]]
            candidates = {named[ns, name] for ns in ns_set if (ns, name) in named}
            if candidates:
                key = "\x1e".join(sorted(candidates))
                public = any(abc.namespaces[ns][0] in (8, 0x16)
                             and not abc.str_at(abc.namespaces[ns][1]) for ns in ns_set)
                result[i] = "\x1fM" + key if public or len(candidates) > 1 else key
    return result


def needs_member_names(abc) -> bool:
    """Old objects without RTQName or colliding names keep their exact ABI."""
    kinds = {mn["kind"] for mn in abc.multinames if mn}
    if kinds & {0x0f, 0x10, 0x11, 0x12} or member_names(abc):
        return True
    if kinds & {0x1b, 0x1c}:
        from compiler.avm2.abc_ir import decode_method
        for body in abc.method_bodies:
            if not body or not any(b in body.code for b in (4, 5, 0x45, 0x4e)):
                continue
            for ins in decode_method(body.code):
                if ins.name in ("getsuper", "setsuper", "callsuper", "callsupervoid"):
                    if abc.mn_at(ins.operands[0])["kind"] in (0x1b, 0x1c):
                        return True
    return False
