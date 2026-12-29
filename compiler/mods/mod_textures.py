"""Make optional, lossless renderer atlases for the imported SWF graphics."""
from __future__ import annotations

import json
import os
from pathlib import Path
import struct
import subprocess
import zlib


def current(path, manifest, *, verify=False):
    """Check the native cache index. CRC each data page when explicitly auditing."""
    try:
        size = path.stat().st_size
        with path.open("rb") as f:
            magic, version, source, regions, pages = struct.unpack("<5I", f.read(20))
            if (magic != 0x41545642 or version != 2 or source != zlib.crc32(manifest)
                    or not 0 < regions <= 131072 or not 0 < pages <= 4096):
                return False
            f.seek(regions * 36, 1)
            entries = [struct.unpack("<5I", f.read(20)) for _ in range(pages)]
            start = f.tell()
            for width, height, length, offset, crc in entries:
                if (not 0 < width <= 4096 or not 0 < height <= 4096
                        or not 0 < length <= 80 * 1024 * 1024
                        or offset != start or offset + length > size):
                    return False
                if verify and zlib.crc32(f.read(length)) != crc:
                    return False
                start += length
            return start == size
    except (OSError, struct.error):
        return False


def prepare_atlases(root: Path, data, *, verify=False, errors=None):
    """Keep original PNGs available for unsupported dimensions or a missing tool."""
    tool = root / "engine/build/Release/bvn_pack_textures.exe"
    cache = root / "data/mod_cache"
    directory = cache / "textures"
    jobs = []
    valid = 0
    # An available-only build must audit both existing pages and newly
    # published files. The normal mode retains its optional PNG fallback.
    audit = verify or errors is not None
    for sha in dict.fromkeys(data["movies"].values()):
        key = "mod_" + sha[:24]
        try:
            manifest = (cache / "gfxpack" / ("gfxpack_" + key + ".json")).read_bytes()
            if current(directory / (key + ".bvt"), manifest, verify=audit):
                valid += 1
                continue
            pack = json.loads(manifest)
            if any(0 < s["w"] <= 4094 and 0 < s["h"] <= 4094
                   for kind in ("shapes", "bitmaps") for s in pack[kind].values()):
                jobs.append(key)
        except (OSError, ValueError, KeyError, TypeError, AttributeError) as exc:
            if errors is None:
                raise
            errors[sha] = f"Invalid texture manifest: {exc}"
    print(f"[atlas] ready={valid} pending={len(jobs)}", flush=True)
    if not jobs or verify or not tool.is_file():
        return jobs
    env = dict(os.environ)
    env.pop("BVN_ATLAS_PATH", None)
    env.pop("BVN_NO_ATLAS", None)
    failed = []
    for start in range(0, len(jobs), 40):
        batch = jobs[start:start+40]
        try:
            result = subprocess.run([tool, "--mods", *batch], cwd=root, env=env,
                                    creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            if not result.returncode and errors is None:
                continue
        except OSError as error:
            print(f"[atlas] {error}", flush=True)
        for key in batch:
            path = directory / (key + ".bvt")
            try:
                manifest = (cache / "gfxpack" / ("gfxpack_" + key + ".json")).read_bytes()
                if current(path, manifest, verify=audit):
                    continue
            except OSError:
                if errors is None:
                    raise
            failed.append(key)
    if failed:
        print("[atlas] individual PNG fallback:", *failed, flush=True)
    return failed
