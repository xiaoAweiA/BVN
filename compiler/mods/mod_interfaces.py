"""Identify BVN ports on an AS3 document rather than on an unrelated symbol."""
from compiler.avm2.abc_parser import iter_swf_abc, parse_abc

PORTS = {
    "fighter": ({"initFighter"}, {"setFighterCtrler", "setFighterMcCtrler"}),
    "assistant": ({"setAssistCtrler"},),
}


def document_info(raw: bytes, *, blocks=None):
    symbols = {}
    classes = {}
    for block_name, block in iter_swf_abc(raw, symbols=symbols):
        abc = parse_abc(block)
        if blocks is not None:
            blocks.append(dict(name=block_name, classes=len(abc.classes), scripts=len(abc.scripts),
                               methods=len(abc.methods), bodies=len(abc.method_bodies)))
        for item in abc.instances:
            if not item:
                continue
            name = abc.mn_qname(item.name).replace(":", ".")
            parent = abc.mn_qname(item.super_name).replace(":", ".")
            methods = {abc.mn_name(t.name) for t in item.traits if t.kind in (1, 5)}
            classes[name] = parent, methods
    root = symbols.get(0, "").replace(":", ".")
    # Some BVN libraries have an empty stage and export the playable symbol.
    # Restrict this to the documented linkage name when no document exists.
    exported = ""
    if not root and "main_mc" in symbols.values() and "main_mc" in classes:
        exported = "main_mc"
    public = set()
    walked = set()
    cls = root or exported
    while cls in classes and cls not in walked:
        walked.add(cls)
        cls, methods = classes[cls]
        public.update(methods)
    roles = [kind for kind, choices in PORTS.items() if any(group <= public for group in choices)]
    return dict(document=root, export=exported if roles else "", roles=roles, methods=sorted(public))


def missing_entry(path, role):
    if role in document_info(path.read_bytes())["roles"]:
        return None
    return "missing " + " or ".join("+".join(sorted(x)) for x in PORTS[role])
