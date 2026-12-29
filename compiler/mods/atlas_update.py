"""Reuse compressed pages when a texture-only import adds source bitmaps."""
from __future__ import annotations

import json
import os
from pathlib import Path
from compiler import ROOT
import re
import shutil
import struct
import subprocess
import tempfile
import zlib

from compiler.mods.mod_textures import current


_HEADER = struct.Struct("<5I")
_REGION = struct.Struct("<7I4H")
_PAGE = struct.Struct("<5I")
_COVERAGE = struct.Struct("<7I")


def _coverage_path(atlas: Path) -> Path:
    return atlas.parent / "coverage" / (atlas.stem + ".bvc")


def _coverage_stamp(path: Path) -> tuple[int, ...]:
    with path.open("rb") as stream:
        magic, version, source, count, pages = _HEADER.unpack(stream.read(_HEADER.size))
        if magic != 0x41545642 or version != 2 or not 0 < count <= 131072 or not 0 < pages <= 4096:
            raise ValueError("invalid atlas")
        regions = stream.read(count * _REGION.size)
        entries = stream.read(pages * _PAGE.size)
        if len(regions) != count * _REGION.size or len(entries) != pages * _PAGE.size:
            raise ValueError("incomplete atlas")
    return 0x434E5642, 1, source, count, zlib.crc32(regions), zlib.crc32(entries)


def _merged_coverage(parts, combined: Path) -> Path | None:
    """Reuse coverage in exactly the same region order as the page combiner."""
    try:
        blocks = []
        for path, _ in parts:
            stamp = _coverage_stamp(path)
            with _coverage_path(path).open("rb") as stream:
                header = _COVERAGE.unpack(stream.read(_COVERAGE.size))
                block = stream.read(stamp[3] * 64 + 1)
            if (header[:-1] != stamp or len(block) != stamp[3] * 64
                    or zlib.crc32(block) != header[-1]):
                return None
            blocks.append(block)
        merged = b"".join(blocks)
        stamp = _coverage_stamp(combined)
        if len(merged) != stamp[3] * 64:
            return None
        target = _coverage_path(combined)
        target.parent.mkdir(exist_ok=True)
        target.write_bytes(_COVERAGE.pack(*stamp, zlib.crc32(merged)) + merged)
        return target
    except (OSError, ValueError, struct.error):
        # Stale or missing coverage is safe. The player checks the stamp
        # before enabling any visibility shortcuts.
        return None


def _entries(index):
    return {(flag, int(key)): (image["w"], image["h"], image["tex"])
            for flag, group in enumerate(("shapes", "bitmaps"))
            for key, image in index[group].items()
            if 0 < image["w"] <= 4094 and 0 < image["h"] <= 4094}


def _combine(parts, target: Path, new: bytes):
    """Write a v2 atlas with updated page references and unchanged compressed data."""
    expected = _entries(json.loads(new))
    regions, pages, sources = [], [], []
    for path, manifest in parts:
        if not current(path, manifest):
            raise ValueError("atlas does not match its original manifest")
        entries = _entries(json.loads(manifest))
        with path.open("rb") as stream:
            _, _, _, count, n = _HEADER.unpack(stream.read(_HEADER.size))
            tables = list(_REGION.iter_unpack(stream.read(count * _REGION.size)))
            blocks = list(_PAGE.iter_unpack(stream.read(n * _PAGE.size)))
            sources.append((path, stream.tell(), blocks))
        for symbol, flag, page, x, y, w, h, left, top, right, bottom in tables:
            key = (flag, symbol)
            image = entries.pop(key, None)
            if (not image or expected.pop(key, None) != image or image[:2] != (w, h)
                    or page >= n or not x or not y or x + w >= blocks[page][0]
                    or y + h >= blocks[page][1] or left + right > w or top + bottom > h):
                raise ValueError("invalid or changed atlas region")
            regions.append((symbol, flag, page + len(pages), x, y, w, h, left, top, right, bottom))
        if entries:
            raise ValueError("incomplete source atlas")
        pages.extend(blocks)
    if expected or len(regions) > 131072 or len(pages) > 4096:
        raise ValueError("atlas would be incomplete or too large")
    offset = _HEADER.size + len(regions) * _REGION.size + len(pages) * _PAGE.size
    with target.open("xb") as out:
        out.write(_HEADER.pack(0x41545642, 2, zlib.crc32(new), len(regions), len(pages)))
        for region in regions:
            out.write(_REGION.pack(*region))
        for w, h, length, _, crc in pages:
            out.write(_PAGE.pack(w, h, length, offset, crc))
            offset += length
        if offset > 0xffffffff:
            raise ValueError("atlas exceeds 32-bit offsets")
        for path, start, blocks in sources:
            with path.open("rb") as stream:
                stream.seek(start)
                for _, _, length, _, crc in blocks:
                    page = stream.read(length)
                    if len(page) != length or zlib.crc32(page) != crc:
                        raise ValueError("damaged source page")
                    out.write(page)
    if not current(target, new):
        raise ValueError("invalid extended atlas")


def extend(manifest: Path, old: bytes, images: list[Path], *, tool=None):
    """Best effort. A missing or incompatible atlas goes through prepare_atlases."""
    if manifest.parent.name != "gfxpack":
        return False
    key = manifest.stem.removeprefix("gfxpack_")
    if not re.fullmatch(r"mod_[a-f0-9]{24}", key):
        return False
    atlas = manifest.parent.parent / "textures" / (key + ".bvt")
    if not current(atlas, old):
        return False
    if tool is None:
        tool = ROOT / "engine/build/Release/bvn_pack_textures.exe"
    try:
        before = atlas.stat()
        new = manifest.read_bytes()
        index = json.loads(new)
        previous = json.loads(old)
        if (index["id"] != key or previous["id"] != key
                or index["swf_sha256"] != previous["swf_sha256"]):
            return False
        extra = {k: v for k, v in index["bitmaps"].items() if k not in previous["bitmaps"]}
        available = {p.name: p for p in images}
        if any(not k.isdecimal() or v["tex"] != f"tex_b{k}.png"
               or v["tex"] not in available for k, v in extra.items()):
            return False
        if extra and not tool.is_file():
            return False
        with tempfile.TemporaryDirectory(dir=atlas.parent, prefix=".extend-") as work:
            root = Path(work)
            # Tile-only changes can reuse existing bitmap regions. The
            # combiner validates every rectangle and compressed page.
            parts = [(atlas, old)]
            if extra:
                cache = root / "data/mod_cache"
                folder = cache / "gfxpack" / manifest.stem
                folder.mkdir(parents=True)
                for entry in extra.values():
                    name = entry["tex"]
                    shutil.copyfile(available[name], folder / name)
                data = json.dumps(dict(index, shapes={}, bitmaps=extra), ensure_ascii=False).encode("utf8")
                folder.with_suffix(".json").write_bytes(data)
                env = {k: v for k, v in os.environ.items() if not k.startswith("BVN_")}
                subprocess.run([tool, "--mods", key], cwd=root, env=env, check=True,
                               stdout=subprocess.DEVNULL, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
                parts.append((cache / "textures" / atlas.name, data))
            combined = root / atlas.name
            _combine(parts, combined, new)
            coverage = _merged_coverage(parts, combined)
            after = atlas.stat()
            if ((before.st_size, before.st_mtime_ns) != (after.st_size, after.st_mtime_ns)
                    or new != manifest.read_bytes()):
                return False
            combined.replace(atlas)
            if coverage:
                try:
                    target = _coverage_path(atlas)
                    target.parent.mkdir(exist_ok=True)
                    coverage.replace(target)
                except OSError:
                    pass  # Keep using the complete, already installed atlas.
        return True
    except (OSError, ValueError, IndexError, KeyError, AttributeError, TypeError, struct.error,
            subprocess.CalledProcessError):
        return False
