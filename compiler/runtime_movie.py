"""One-shot compiler for an in-memory Loader.loadBytes application.

The host sends DoABC blocks in their original order. Neither the movie nor
the input blocks are written to disk. Only transient compiler outputs use
a private temporary directory. The reply is a manifest and a linked object.
"""
import contextlib
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import sys
import tempfile

if __name__ == "__main__":
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from compiler.avm2.aot_build import _build_blocks


def read_blocks(stream):
    def read(n):
        data = stream.read(n)
        if len(data) != n:
            raise ValueError("Truncated ABC stream")
        return data

    def number():
        return struct.unpack("<I", read(4))[0]

    count = number()
    if not 0 < count <= 65535:
        raise ValueError("Invalid block count")
    blocks = []
    budget = 128 << 20
    for i in range(count):
        length = number()
        if not 0 < length <= budget:
            raise ValueError("Invalid ABC length")
        blocks.append((str(i), read(length)))
        budget -= length
    return blocks


def prepare_textures(sha, name, raw):
    # Same compact texture format as the offline folder importer.
    from compiler.mods import mod_bundle, mod_graphics
    output = Path("data/gfxpack")
    if not output.is_dir() or mod_graphics._cached(output, name, sha):
        return
    with tempfile.TemporaryDirectory(prefix="bvn-graphics-") as temp:
        with mod_graphics.compact_images(True) as images:
            index = mod_graphics.build_gfx_pack("memory.swf", temp, name, False, textures_only=True,
                                                source_name="memory.swf", raw=raw)
        if index["swf_sha256"] != sha:
            raise ValueError("Movie digest mismatch")
        folder = Path(temp) / ("gfxpack_" + name)
        target = output / folder.name
        mod_bundle.bundle(folder, target.with_suffix(".zip"), index, images=images)
        dst = target.with_suffix(".json")
        with tempfile.NamedTemporaryFile(dir=output, delete=False) as stream:
            stream.write(folder.with_suffix(".json").read_bytes())
        os.replace(stream.name, dst)


def compile_stream(sha, source, target):
    if not re.fullmatch("[0-9a-f]{64}", sha):
        raise ValueError("Invalid movie identity")
    blocks = read_blocks(source)
    name = "doc_" + sha[:24]
    size = struct.unpack("<I", source.read(4))[0]
    if size:
        if size > 256 << 20:
            raise ValueError("Movie is too large")
        raw = source.read(size)
        if len(raw) != size or hashlib.sha256(raw).hexdigest() != sha:
            raise ValueError("Movie digest mismatch")
        with contextlib.redirect_stdout(sys.stderr):
            prepare_textures(sha, name, raw)
        del raw
    os.environ["BVN_AOT_OPT"] = "0"
    # Store only generated native code. Reuse requires the same source,
    # compiler generation, byte count and object hash.
    cache = Path(__file__).resolve().parents[1] / "imports" / "aot-v7"
    path = cache / (sha + ".bin")
    digest = hashlib.sha256()
    for _, block in blocks:
        digest.update(struct.pack("<I", len(block)))
        digest.update(block)
    key = digest.digest()
    try:
        if 64 < path.stat().st_size <= 448 << 20:
            raw = path.read_bytes()
            if raw[:32] == key and raw[32:64] == hashlib.sha256(raw[64:]).digest():
                target.write(raw[64:])
                target.flush()
                return
    except OSError:
        pass
    with tempfile.TemporaryDirectory(prefix="bvn-abc-") as tmp, contextlib.redirect_stdout(sys.stderr):
        meta = _build_blocks(blocks, sha, "memory.swf", tmp, name, False,
                             source_name="memory.swf", strict=True, defer_verify_errors=True)
        if meta["methods_total"] != meta["methods_compiled"] or meta["methods_failed"]:
            raise ValueError("Incomplete module")
        header = json.dumps(meta, ensure_ascii=False, allow_nan=False).encode("utf-8")
        obj = (Path(tmp) / (name + ".obj")).read_bytes()
    payload = struct.pack("<II", len(header), len(obj)) + header + obj
    try:
        cache.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=cache, delete=False) as tmp:
            tmp.write(key)
            tmp.write(hashlib.sha256(payload).digest())
            tmp.write(payload)
        os.replace(tmp.name, path)
    except OSError:
        pass
    target.write(payload)
    target.flush()


if __name__ == "__main__":
    try:
        compile_stream(sys.argv[1], sys.stdin.buffer, sys.stdout.buffer)
    except Exception as exc:
        msg = (type(exc).__name__ + ": " + str(exc)).encode("utf8")[:800]
        sys.stdout.buffer.write(struct.pack("<II", 0, len(msg)) + msg)
        sys.stdout.buffer.flush()
        sys.exit(1)
