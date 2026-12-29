"""Check or repair local SWF graphics for the AS3 host, including embedded movies.

Run from the repository root. The default is read-only. Matching by content allows
the title/select/common_ui packs to be shared by their embedded counterparts.
"""
from __future__ import annotations
import argparse
import hashlib
import json
from pathlib import Path
import struct

from compiler.assets.build_gfx_pack import build_gfx_pack, decompress_swf, export_lossless, parse_bitmap_tag_lenient
from compiler.assets.build_gfx_pack import export_timelines, parse_swf

OUT = Path("data/gfxpack")
REGISTRY = Path("data/aot/embedded/registry.json")


def read(path):
    return json.loads(path.read_text(encoding="utf-8"))


def tags(raw):
    _, body = decompress_swf(raw)
    pos = (5 + (body[0] >> 3) * 4 + 7) // 8 + 4
    while pos + 2 <= len(body):
        header, = struct.unpack_from("<H", body, pos)
        pos += 2
        code, size = divmod(header, 64)
        if not code:
            return
        if size == 63:
            size, = struct.unpack_from("<I", body, pos)
            pos += 4
        if size > len(body) - pos:
            raise ValueError("truncated SWF tag")
        yield code, body[pos:pos+size]
        pos += size


def inspect_movie(path, sha, packs, repair, pack_id=None):
    raw = path.read_bytes()
    if hashlib.sha256(raw).hexdigest() != sha:
        raise ValueError("source and AOT registry differ")
    index = packs.get(sha)
    if index is None:
        if not repair:
            raise ValueError("no matching gfxpack")
        target = OUT / f"gfxpack_{pack_id or path.stem}.json"
        if target.exists():
            raise ValueError(f"{target} belongs to a different SWF")
        index = build_gfx_pack(str(path), str(OUT), id_hint=pack_id)
        packs[sha] = index
    folder = OUT / ("gfxpack_" + index["id"])
    exports = set(map(int, index["classMap"]))
    shapes, bitmaps, lossless = set(), set(), {}
    for code, data in tags(raw):
        if code not in (2, 22, 32, 83, 6, 21, 35, 90, 20, 36):
            continue
        cid, = struct.unpack_from("<H", data)
        if code in (2, 22, 32, 83):
            shapes.add(str(cid))
        elif code not in (20, 36):
            bitmaps.add(str(cid))
        elif cid in exports:
            bitmaps.add(str(cid))
            if str(cid) not in index["bitmaps"]:
                lossless[cid] = (code, data)
    if lossless and repair:
        decoded = {cid: parse_bitmap_tag_lenient(*tag) for cid, tag in lossless.items()}
        index["bitmaps"].update(export_lossless(decoded, exports, folder))
        tmp = folder.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(index, ensure_ascii=False), encoding="utf-8")
        tmp.replace(folder.with_suffix(".json"))
    missing = []
    for key, ids in (("shapes", shapes), ("bitmaps", bitmaps)):
        for cid in sorted(ids):
            entry = index[key].get(cid)
            image = folder / entry["tex"] if entry else None
            if not image or not image.is_file():
                missing.append(f"{key}/{cid}")
                continue
            with image.open("rb") as f:
                head = f.read(24)
            if (len(head) != 24 or not head.startswith(b"\x89PNG\r\n\x1a\n") or
                    struct.unpack_from(">II", head, 16) != (entry["w"], entry["h"])):
                missing.append(image.name)
    if missing and repair:
        build_gfx_pack(str(path), str(OUT), id_hint=index["id"])
        packs[sha] = read(folder.with_suffix(".json"))
        return inspect_movie(path, sha, packs, False)
    if missing:
        raise ValueError(f"{len(missing)} missing or malformed: {missing[:8]}")
    print(f"{path.name} -> {index['id']} shapes={len(shapes)} bitmaps={len(bitmaps)}")
    return len(shapes) + len(bitmaps)


def main():
    options = argparse.ArgumentParser(description=__doc__)
    options.add_argument("--repair", action="store_true", help="build missing textures from local SWFs")
    options.add_argument("--refresh-timelines", action="store_true",
                         help="rebuild the offline display snapshots from verified SWFs without rebaking textures")
    args = options.parse_args()
    packs = {}
    for path in sorted(OUT.glob("gfxpack_*.json")):
        pack = read(path)
        packs[pack["swf_sha256"]] = pack
    registry = read(REGISTRY)
    sources = {sha: Path(entry["swf"]) for sha, entry in registry.items()}
    for path in sorted(Path("reference/swf_output_344/extracted/swf_output/assets/map").glob("*.swf")):
        sources[hashlib.sha256(path.read_bytes()).hexdigest()] = path
    total = errors = 0
    for sha, path in sources.items():
        try:
            entry = registry.get(sha, {})
            pack_id = entry.get("id") if "/assets/fighter/" in entry.get("swf", "") else None
            total += inspect_movie(path, sha, packs, args.repair, pack_id)
            if args.refresh_timelines:
                pack = packs[sha]
                updated = export_timelines(parse_swf(path.read_bytes()))
                if any(pack.get(k) != v for k, v in updated.items()):
                    pack.update(updated)
                    target = OUT / ("gfxpack_" + pack["id"] + ".json")
                    tmp = target.with_suffix(".json.tmp")
                    tmp.write_text(json.dumps(pack, ensure_ascii=False), encoding="utf-8")
                    tmp.replace(target)
                    print(f"  refreshed {pack['id']}")
        except (OSError, KeyError, ValueError, struct.error) as exc:
            print(f"FAIL {path}: {exc}")
            errors += 1
    print(f"movies={len(sources)} textures={total} failures={errors}")
    return int(bool(errors))


if __name__ == "__main__":
    raise SystemExit(main())
