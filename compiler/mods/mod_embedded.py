"""Discover standard SWFs stored verbatim in DefineBinaryData tags.

The same SHA-256 keys are used by the SWF loader and the existing AOT and
graphics builders. A child is a dependency, never a fighter or a file URL.
"""
from __future__ import annotations

import hashlib
import json
import lzma
from pathlib import Path
import struct
import zlib

LIMIT = 256 << 20
MAX_DEPTH = 16
MAX_CHILDREN = 4096
INDEX = "index/embedded-v1.json"


def _valid_digest(value):
    return isinstance(value, str) and len(value) == 64 and not set(value) - set("0123456789abcdef")


def read_index(cache, name=INDEX):
    path = cache / name
    if not path.is_file():
        return {}
    obj = json.loads(path.read_bytes())
    if not isinstance(obj, dict) or any(
            not _valid_digest(parent) or not isinstance(children, list)
            or len(children) > MAX_CHILDREN or any(not _valid_digest(k) for k in children)
            for parent, children in obj.items()):
        raise ValueError("Invalid embedded SWF index")
    return obj


def _body(data):
    if len(data) < 8 or len(data) > LIMIT:
        raise ValueError("Invalid SWF length")
    declared = struct.unpack_from("<I", data, 4)[0]
    if declared > LIMIT:
        raise ValueError("SWF exceeds loader limit")
    sig = data[:3]
    if sig == b"FWS":
        return memoryview(data)[8:]
    if sig == b"CWS":
        stream = zlib.decompressobj()
        result = stream.decompress(memoryview(data)[8:], LIMIT + 1)
        if len(result) > LIMIT or not stream.eof and len(result) + 8 != declared:
            raise ValueError("Invalid compressed SWF")
        return result
    if sig == b"ZWS" and len(data) >= 17:
        prop, size = struct.unpack_from("<BI", data, 12)
        if size > LIMIT:
            raise ValueError("Invalid SWF dictionary size")
        decoder = lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=[dict(
            id=lzma.FILTER_LZMA1, dict_size=max(4096, size), lc=prop % 9,
            lp=(prop // 9) % 5, pb=prop // 45)])
        result = decoder.decompress(memoryview(data)[17:], max_length=LIMIT + 1)
        if len(result) > LIMIT or not decoder.eof and len(result) + 8 != declared:
            raise ValueError("Invalid LZMA SWF")
        return result
    raise ValueError("Unrecognized SWF header")


def children(data):
    """Do not match random signatures within a sound, bitmap or arbitrary blob."""
    body = _body(data)
    if not body:
        return
    pos = (5 + (body[0] >> 3) * 4 + 7) // 8 + 4
    while pos + 2 <= len(body):
        header = struct.unpack_from("<H", body, pos)[0]
        pos += 2
        code, n = header >> 6, header & 63
        if not code:
            break
        if n == 63:
            if pos + 4 > len(body):
                break
            n = struct.unpack_from("<I", body, pos)[0]
            pos += 4
        end = pos + n
        if end > len(body):
            break
        if code == 87 and n >= 20:
            # UI16 character ID followed by the reserved UI32.
            start = pos + 6
            if body[start:start+3] in (b"FWS", b"CWS", b"ZWS"):
                raw = bytes(body[start:end])
                size = struct.unpack_from("<I", raw, 4)[0]
                if 14 <= size <= LIMIT and raw[3] > 0:
                    yield raw
        pos = end


def source_path(cache, key):
    if not _valid_digest(key):
        raise ValueError("Invalid embedded SWF digest")
    return cache / "embedded" / (key + ".swf")


def dependencies(index, roots):
    """Map each transitive dependency to every root requiring it."""
    result = {}
    for root in set(roots):
        queue = [(root, 0)]
        visited = {root}
        for parent, depth in queue:
            for child in index.get(parent, ()):
                if child in visited:
                    continue
                if depth >= MAX_DEPTH or len(visited) > MAX_CHILDREN:
                    raise ValueError("Embedded SWF dependency limit exceeded")
                visited.add(child)
                result.setdefault(child, set()).add(root)
                queue.append((child, depth + 1))
    return result


def prepare(cache: Path, inventory: dict, store):
    """Index only new parents. Recreate lost child inputs from the parent tag."""
    index = read_index(cache)
    dirty = False
    checked = set()
    pending = [(key, path, 0) for key, path in inventory.items()]
    found = {}
    for key, path, depth in pending:
        if key in checked:
            continue
        checked.add(key)
        known = index.get(key)
        if known is None or any(not source_path(cache, k).is_file() or
                hashlib.sha256(source_path(cache, k).read_bytes()).hexdigest() != k for k in known):
            raw = path.read_bytes()
            if hashlib.sha256(raw).hexdigest() != key:
                raise ValueError(f"Movie changed during import: {path.name}")
            known = {}
            try:
                for content in children(raw):
                    child = hashlib.sha256(content).hexdigest()
                    if child in known:
                        continue
                    if depth >= MAX_DEPTH or len(known) >= MAX_CHILDREN:
                        raise OverflowError("Embedded SWF dependency limit exceeded")
                    if child not in found:
                        store(source_path(cache, child), content)
                    known[child] = True
            except (ValueError, zlib.error, lzma.LZMAError):
                # Let the existing movie verifier report a failed root SWF
                # independently. Do not cache a negative result for bad data.
                continue
            index[key] = sorted(known)
            dirty = True
        for child in known:
            if child not in found:
                source = source_path(cache, child)
                found[child] = source
                pending.append((child, source, depth + 1))
    if dirty:
        store(cache / INDEX, json.dumps(index, sort_keys=True, separators=(",", ":")).encode("ascii"))
    return found
