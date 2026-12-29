"""Pack the PNG fallback for a mod into one ordinary, uncompressed ZIP.

BVT is the GPU-ready fast path. Keeping the original lossless PNGs together
lets the loader use software BitmapData, rebuild an atlas, and run without
the GPU cache without needing hundreds of thousands of directory entries.
"""
from __future__ import annotations
import os
from pathlib import Path
import re
import shutil
import tempfile
import zipfile


def names(pack):
    return {entry["tex"] for kind in ("shapes","bitmaps") for entry in pack[kind].values()}


def current(archive, pack, *, verify=False):
    try:
        with zipfile.ZipFile(archive,"r") as src:
            found = set()
            for item in src.infolist():
                if (not re.fullmatch(r"tex_[bs][0-9]{1,9}\.png",item.filename)
                        or item.filename in found or item.flag_bits or item.compress_type != zipfile.ZIP_STORED
                        or not 32 < item.file_size <= 256*1024**2
                        or item.file_size != item.compress_size):
                    return False
                found.add(item.filename)
            if not names(pack) <= found:
                return False
            return not verify or src.testzip() is None
    except (ValueError,OSError,KeyError,zipfile.BadZipFile,RuntimeError):
        return False


def bundle(directory: Path, destination: Path, pack, *, images=None):
    """Write a complete archive before publishing the corresponding index."""
    required = names(pack)
    if not required:
        return
    if len(required)>=65535:
        raise ValueError("too many fallback images for a standard ZIP")
    destination.parent.mkdir(parents=True,exist_ok=True)
    temp = destination.with_name(f".{destination.name}.{os.getpid()}.partial")
    try:
        with zipfile.ZipFile(temp,"w",compression=zipfile.ZIP_STORED,allowZip64=False) as dst:
            for name in sorted(required):
                if not re.fullmatch(r"tex_[bs][0-9]{1,9}\.png",name):
                    raise ValueError("unexpected texture name "+str(name))
                dst.writestr(name, images[name] if images and name in images else (directory/name).read_bytes())
        if not current(temp,pack,verify=True):
            raise ValueError(f"incomplete texture archive {destination.name}")
        os.replace(temp,destination)
    finally:
        temp.unlink(missing_ok=True)


def add_sources(archive: Path, images: list[Path], pack: dict) -> None:
    """Publish a ZIP readable by both indexes, keeping old PNGs byte-for-byte."""
    if not images:
        if not current(archive, pack):
            raise ValueError(f"missing texture in {archive.name}")
        return
    # Never edit the live archive. A concurrent reader can continue using
    # its old manifest if publication stops between the ZIP and JSON renames.
    before = archive.stat()
    with tempfile.TemporaryDirectory(dir=archive.parent, prefix=".bundle-") as work:
        temp = Path(work) / archive.name
        shutil.copyfile(archive, temp)
        added = False
        with zipfile.ZipFile(temp, "a", compression=zipfile.ZIP_STORED, allowZip64=False) as out:
            existing = set(out.namelist())
            if len(existing | {path.name for path in images}) >= 65535:
                raise ValueError("too many fallback images for a standard ZIP")
            for path in images:
                if not re.fullmatch(r"tex_b[0-9]{1,9}\.png", path.name):
                    raise ValueError(f"unexpected source texture {path.name}")
                data = path.read_bytes()
                if path.name in existing:
                    if out.read(path.name) != data:
                        raise ValueError(f"conflicting source texture {path.name}")
                else:
                    out.writestr(path.name, data)
                    added = True
        if not current(temp, pack, verify=True):
            raise ValueError(f"incomplete texture archive {archive.name}")
        if added:
            after = archive.stat()
            if (before.st_size, before.st_mtime_ns) != (after.st_size, after.st_mtime_ns):
                raise RuntimeError(f"archive changed during upgrade: {archive}")
            temp.replace(archive)
