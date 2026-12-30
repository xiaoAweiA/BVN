"""Capabilities emitted by the AOT compiler and checked before reusing old objects."""
from __future__ import annotations

import hashlib
import lzma
from pathlib import Path
import struct
import zlib

from compiler.avm2.member_names import MEMBER_NAMESPACES, needs_member_names


NUMERIC_CONVERSIONS = 1
REFERENCE_CONVERSIONS = 1
LEXICAL_CALLS = 1
INTEGER_PRODUCTS = 1
PROPERTY_WRITES = 1

# Only verified AVM2 frame failures can be deferred until the first call.
# Stack errors #1023/1024 retain their separate depth and bound evidence.
FRAME_ERRORS = {
    1011: "illegal opcode for ABC version",
    1032: "constant pool index out of range",
    1051: "illegal early binding",
    1072: "zero dispatch id",
    1017: "scope stack overflow",
    1018: "scope stack underflow",
    1019: "getscopeobject out of bounds",
    1020: "falling off the end of a method",
    1021: "invalid branch target",
    1025: "invalid local register",
    1030: "inconsistent operand stack",
    1031: "inconsistent scope depth",
    1054: "invalid exception handler",
    1107: "invalid method frame",
    1113: "invalid activation or catch index",
    1124: "duplicate hasnext2 registers",
}


def reference_compatible(manifest: dict, source: Path | None) -> bool:
    """A legacy object can be reused only if it needs none of the new checks."""
    check_refs = "referenceConversions" not in manifest
    check_names = "memberNamespaces" not in manifest
    check_calls = "lexicalCalls" not in manifest
    check_products = "integerProducts" not in manifest
    check_writes = "propertyWrites" not in manifest
    for field, current in (("referenceConversions", REFERENCE_CONVERSIONS),
                           ("memberNamespaces", MEMBER_NAMESPACES), ("lexicalCalls", LEXICAL_CALLS),
                           ("integerProducts", INTEGER_PRODUCTS), ("propertyWrites", PROPERTY_WRITES)):
        if field in manifest and (type(manifest[field]) is not int or manifest[field] != current):
            return False
    if not (check_refs or check_names or check_calls or check_products or check_writes):
        return True
    if not manifest["methods_total"]:
        return True
    if source is None:
        return False
    from compiler.avm2.abc_parser import AbcError, iter_swf_abc, parse_abc
    from compiler.avm2.llvm_codegen import CodegenError, needs_reference_conversions, needs_lexical_calls, needs_integer_products, needs_property_writes
    try:
        raw = source.read_bytes()
        if hashlib.sha256(raw).hexdigest() != manifest["swf_sha256"]:
            return False
        blocks = iter_swf_abc(raw)
        for _, block in blocks:
            abc = parse_abc(block)
            if ((check_refs and needs_reference_conversions(abc)) or
                    (check_names and needs_member_names(abc)) or
                    (check_calls and needs_lexical_calls(abc)) or
                    (check_products and needs_integer_products(abc)) or
                    (check_writes and needs_property_writes(abc))):
                return False
        return bool(blocks)
    except (AbcError, CodegenError, OSError, ValueError, KeyError, IndexError,
            OverflowError, struct.error, zlib.error, lzma.LZMAError):
        return False


def numeric_compatible(manifest: dict, source: Path | None, *, check_arguments: bool = False) -> bool:
    """Accept unstamped code only after proving this compiler adds no conversion guards."""
    if "numericConversions" in manifest:
        version = manifest["numericConversions"]
        return type(version) is int and version == NUMERIC_CONVERSIONS
    if not manifest["methods_total"]:
        return True
    if source is None:
        return False
    from compiler.avm2.abc_parser import AbcError, iter_swf_abc, parse_abc
    from compiler.avm2.llvm_codegen import CodegenError, needs_numeric_conversions
    try:
        raw = source.read_bytes()
        if hashlib.sha256(raw).hexdigest() != manifest["swf_sha256"]:
            return False
        blocks = iter_swf_abc(raw)
        del raw
        for _, block in blocks:
            abc = parse_abc(block)
            if check_arguments and any(m.flags & 1 for m in abc.methods):
                return False
            if needs_numeric_conversions(abc):
                return False
        return bool(blocks)
    except (AbcError, CodegenError, OSError, ValueError, KeyError, IndexError,
            OverflowError, struct.error, zlib.error, lzma.LZMAError):
        return False
