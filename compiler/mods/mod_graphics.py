"""Build native SWF textures for an external assets folder without modifying it.

    python -m compiler.mods.mod_graphics <assets> data/mod_cache/gfxpack --jobs 2

The native host reads AS3 and timelines from the source SWF. This cache only
needs the textures and symbol bindings, keyed by the original SWF file bytes.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import sys
import tempfile
import xml.etree.ElementTree as ET
from concurrent.futures import ProcessPoolExecutor, as_completed
from pathlib import Path

from compiler.assets.build_gfx_pack import build_gfx_pack, compact_images, has_point_jpegs, has_source_surfaces, upgrade_bitmap_refs
from compiler.mods import atlas_update
from compiler.mods import mod_bundle


def _ordered_files(root: Path) -> list[Path]:
    paths = [p for p in sorted(root.rglob("*")) if p.suffix.lower() == ".swf" and p.is_file()]
    files = {p.relative_to(root).as_posix().casefold(): p for p in paths}
    ordered = {}

    def add(key: str):
        key = key.replace("\\", "/").casefold().removeprefix("./").removeprefix("assets/")
        if key in files:
            ordered[files[key]] = None

    add("effect.swf")
    groups = []
    for name in ("fighter", "assist", "map"):
        try:
            config = ET.parse(root / "config" / f"{name}.xml")
            group = [item.get("url", "") for item in config.iter("file")]
        except (OSError, ET.ParseError):
            group = []
        groups.append(group)
    # Make a first match playable before processing the rest of the roster.
    for group in groups:
        for key in group[:2]:
            add(key)
    for group in groups:
        for key in group:
            add(key)
    for path in paths:
        ordered[path] = None
    return list(ordered)


def _sha(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as src:
        for chunk in iter(lambda: src.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _cached(output: Path, key: str, digest: str) -> bool:
    folder = output / f"gfxpack_{key}"
    try:
        pack = json.loads(folder.with_suffix(".json").read_text(encoding="utf8"))
        if (pack["schema"] != "bvn-gfxpack/1" or pack["id"] != key or
                pack["swf_sha256"] != digest or pack["stats"]["shape_fail"] or
                pack["stats"].get("bitmap_errors")):
            return False
        archive = folder.with_suffix(".zip")
        if archive.is_file():
            return mod_bundle.current(archive, pack)
        if not pack["shapes"] and not pack["bitmaps"]:
            return True
        with os.scandir(folder) as files:
            available = {entry.name for entry in files if entry.is_file() and entry.stat().st_size > 32}
        return all(item["tex"] in available for group in ("shapes", "bitmaps")
                   for item in pack[group].values())
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return False


def _build(source: Path, output: Path, digest: str, checked: str = "",
           compact=False, previous: str = "", *,
           document: bool = False) -> tuple[str, str]:
    key = ("doc_" if document else "mod_") + digest[:24]
    if _cached(output, key, digest):
        manifest = output / f"gfxpack_{key}.json"
        current = _sha(manifest)
        if current != checked:
            check_jpeg = True
            if current == previous:
                index = json.loads(manifest.read_bytes())
                check_jpeg = has_point_jpegs(index)
                if not check_jpeg and not has_source_surfaces(index):
                    return key, "cached"
            changed = _upgrade_manifest(source.read_bytes(), manifest, key, digest,
                                        include_jpeg=check_jpeg)
            if changed:
                return key, f"{len(changed)} source bitmap references"
        return key, "cached"
    # Publish the index last. Failed imports and concurrent readers must
    # never observe an index pointing at half-written image files.
    compact = compact or (output / f"gfxpack_{key}.zip").is_file()
    with tempfile.TemporaryDirectory(dir=None if compact else output, prefix=".import-") as work:
        staging = Path(work)
        with compact_images(compact) as images:
            index = build_gfx_pack(str(source), work, key, False, textures_only=True,
                                   source_name=source.name if document else None)
        if index["swf_sha256"] != digest:
            raise RuntimeError("source SWF changed during import")
        stats = index["stats"]
        if stats["shape_fail"] or stats.get("bitmap_errors"):
            raise RuntimeError(f"{stats['shape_fail']} failed shapes, {stats.get('bitmap_errors', [])[:3]}")
        if not compact and not _cached(staging, key, digest):
            raise RuntimeError("texture index is incomplete")
        folder = staging / f"gfxpack_{key}"
        target = output / folder.name
        if compact:
            mod_bundle.bundle(folder, target.with_suffix(".zip"), index, images=images)
            dst = target.with_suffix(".json")
            temp = dst.with_name(f".{dst.name}.{os.getpid()}.pending")
            temp.write_bytes(folder.with_suffix(".json").read_bytes())
            os.replace(temp, dst)
            return key, f"{len(index['shapes'])} shapes, {len(index['bitmaps'])} bitmaps in ZIP"
        if not target.exists():
            try:
                folder.rename(target)
            except FileExistsError:
                pass  # A concurrent import published its directory first.
        if folder.exists():
            for texture in folder.iterdir():
                texture.replace(target / texture.name)
        folder.with_suffix(".json").replace(target.with_suffix(".json"))
    return key, f"{len(index['shapes'])} shapes, {len(index['bitmaps'])} bitmaps, {index['seconds']}s"


def _upgrade_manifest(raw: bytes, manifest: Path, key: str, digest: str, *,
                      include_jpeg: bool = True) -> list[int]:
    original = manifest.read_bytes()
    index = json.loads(original)
    if index.get("id") != key or index.get("schema") != "bvn-gfxpack/1":
        raise ValueError(f"invalid graphics index {manifest}")
    with tempfile.TemporaryDirectory(dir=manifest.parent, prefix=".bitmap-") as work:
        symbols = upgrade_bitmap_refs(raw, index, staging=work, include_jpeg=include_jpeg)
        if not symbols:
            return []
        if not _cached(manifest.parent, key, digest):
            raise ValueError(f"incomplete texture cache {manifest}")
        temp = Path(work) / manifest.name
        temp.write_text(json.dumps(index, ensure_ascii=False), encoding="utf8")
        if manifest.read_bytes() != original:
            raise RuntimeError(f"index changed during upgrade: {manifest}")
        # Only generated PNGs are eligible. Never interpret an old manifest
        # entry as an output path, and never overwrite a different texture.
        required = mod_bundle.names(index)
        images = sorted(p for p in Path(work).glob("*.png") if p.name in required)
        archive = manifest.with_suffix(".zip")
        if archive.is_file():
            mod_bundle.add_sources(archive, images, index)
        else:
            folder = manifest.with_suffix("")
            for png in images:
                dst = folder / png.name
                if dst.exists() and _sha(dst) != _sha(png):
                    raise ValueError(f"conflicting source texture {dst}")
            for png in images:
                dst = folder / png.name
                if not dst.exists():
                    png.rename(dst)
        if manifest.read_bytes() != original:
            raise RuntimeError(f"index changed during upgrade: {manifest}")
        temp.replace(manifest)
        # The ZIP and JSON are already complete. Reuse verified pages only
        # for additive changes. Other updates use the regular atlas builder.
        paths = images if archive.is_file() else [folder / p.name for p in images]
        atlas_update.extend(manifest, original, paths)
    return sorted(symbols)


def upgrade_cached_bitmaps(source: Path, output: Path) -> dict[str, list[int]]:
    """Refresh existing texture-only indexes without rerasterizing or deleting PNGs."""
    source, output = Path(source).resolve(), Path(output).resolve()
    if (source / "assets" / "config").is_dir():
        source = source / "assets"
    if not source.is_dir() or not output.is_dir():
        raise NotADirectoryError(source if not source.is_dir() else output)
    seen = set()
    changed = {}
    for path in _ordered_files(source):
        raw = path.read_bytes()
        digest = hashlib.sha256(raw).hexdigest()
        if digest in seen:
            continue
        seen.add(digest)
        key = "mod_" + digest[:24]
        manifest = output / f"gfxpack_{key}.json"
        if not manifest.exists():
            continue
        symbols = _upgrade_manifest(raw, manifest, key, digest)
        if not symbols:
            continue
        changed[key] = symbols
        print(f"[gfx] {path.name}: {key} {len(symbols)} source bitmap references", flush=True)
    return changed


def _read_stamps(path: Path) -> dict:
    try:
        values = json.loads(path.read_bytes())
        return values if isinstance(values, dict) else {}
    except (OSError, ValueError):
        return {}


def prepare_graphics(source: Path, output: Path, jobs: int = 2, *, inventory=None, compact=False) -> dict[str, str]:
    """Return {full source SHA-256: pack id}. Bad files do not block other packs."""
    source, output = Path(source).resolve(), Path(output).resolve()
    if not source.is_dir():
        raise NotADirectoryError(source)
    if inventory is None and (source / "assets" / "config").is_dir():
        source = source / "assets"
    output.mkdir(parents=True, exist_ok=True)
    unique = dict(inventory or {})
    for path in _ordered_files(source) if inventory is None else ():
        try:
            unique.setdefault(_sha(path), path)
        except OSError as exc:
            print(f"[gfx] skipped {path}: {exc}", file=sys.stderr, flush=True)
    workers = min(2, max(1, int(jobs)))
    # Spawn requires an importable __main__ on Windows. Embedded callers and
    # interactive shells still support a deterministic single-process import.
    if not Path(getattr(sys.modules["__main__"], "__file__", "") or "").is_file():
        workers = 1
    # The BVT checksum covers the entire JSON, so avoid changing unaffected
    # indexes just to record a migration version. A missing stamp only costs
    # a recheck of the SWF and has no effect on the cached image data.
    stamps = output / ".bitmap-refs-v5.json"
    checked = _read_stamps(stamps)
    previous = {}
    for version in range(1, 5):
        previous.update(_read_stamps(output / f".bitmap-refs-v{version}.json"))
    updated = dict(checked)
    ready = {}

    def collect(digest, path, task):
        try:
            key, status = task.result() if task else _build(
                path, output, digest, checked.get(digest, ""), compact, previous.get(digest, ""))
            updated[digest] = _sha(output / f"gfxpack_{key}.json")
        except Exception as exc:
            print(f"[gfx] failed {path}: {exc}", file=sys.stderr, flush=True)
            return
        ready[digest] = key
        if status != "cached":
            print(f"[gfx {len(ready)}/{len(unique)}] {path.name} {key} {status}", flush=True)

    if workers == 1:
        for digest, path in unique.items():
            collect(digest, path, None)
    else:
        with ProcessPoolExecutor(max_workers=workers) as pool:
            pending = {pool.submit(_build, path, output, digest, checked.get(digest, ""), compact,
                                   previous.get(digest, "")): (digest, path)
                       for digest, path in unique.items()}
            for task in as_completed(pending):
                collect(*pending[task], task)
    if updated != checked:
        try:
            with tempfile.TemporaryDirectory(dir=output, prefix=".checked-") as work:
                temp = Path(work) / stamps.name
                temp.write_text(json.dumps(updated, sort_keys=True), encoding="utf8")
                temp.replace(stamps)
        except OSError as exc:
            print(f"[gfx] bitmap cache will be rechecked on next import: {exc}", file=sys.stderr)
    print(f"[gfx] {len(ready)}/{len(unique)} unique SWFs available", flush=True)
    return dict(sorted(ready.items()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--upgrade-bitmaps", action="store_true",
                        help="only update cached full-image references; rebuild affected .bvt files afterwards")
    args = parser.parse_args()
    if args.upgrade_bitmaps:
        changed = upgrade_cached_bitmaps(args.source, args.output)
        print(f"[gfx] {len(changed)} updated texture indexes")
        raise SystemExit(0)
    mapping = prepare_graphics(args.source, args.output, args.jobs)
    manifest = args.output / "graphics.json"
    tmp = manifest.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(mapping, indent=2), encoding="utf8")
    tmp.replace(manifest)
