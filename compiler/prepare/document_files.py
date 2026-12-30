"""Read a desktop game's local data without following junctions or copying executables."""
from __future__ import annotations

import json
import os
from pathlib import Path
import stat
import struct
import tempfile
import zlib

from compiler.import_mod import TYPES, digest

SAVE_LIMIT = 1024 * 1024


def linked(path: Path) -> bool:
    try:
        info = path.lstat()
    except FileNotFoundError:
        return False
    return (stat.S_ISLNK(info.st_mode) or
            bool(getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT))


def plain(path: Path) -> bool:
    return not linked(path) and path.resolve() == path.absolute()


def _raise(error):
    raise error


def launch_file(root: Path) -> Path:
    """The desktop host mounts the AIR entry at launch.swf in its output only."""
    default = root / "launch.swf"
    if default.exists() or linked(default):
        return default
    descriptor = root / "META-INF/AIR/application.xml"
    if not plain(descriptor) or not descriptor.is_file() or descriptor.stat().st_size > 256 * 1024:
        return default
    import xml.etree.ElementTree as ET
    try:
        text = descriptor.read_text("utf-8-sig")
        if "<!DOCTYPE" in text:
            return default
        root_xml = ET.fromstring(text)
        name = root_xml.findtext("./{*}initialWindow/{*}content", "").strip()
    except (ET.ParseError, UnicodeError, OSError):
        return default
    if (name and Path(name).name == name and ":" not in name
            and name.lower().endswith(".swf") and plain(root / name)):
        return root / name
    return default


def sources(root: Path, progress=None, *, library=False):
    root = root.resolve(strict=True)
    launch, assets = (root / "launch.swf" if library else launch_file(root)), root / "assets"
    if not library and (not launch.is_file() or not assets.is_dir() or linked(launch) or linked(assets)):
        raise ValueError("请选择包含 launch.swf 和 assets 的完整游戏文件夹。")
    result = {} if library else {"launch.swf": digest(launch)}
    for folder, dirs, names in os.walk(root, onerror=_raise):
        parent = Path(folder)
        dirs[:] = sorted(name for name in dirs if not linked(parent / name))
        rel = parent.relative_to(root)
        assets_dir = rel.parts and rel.parts[0].casefold() == "assets"
        for name in sorted(names):
            path = parent / name
            ext = path.suffix.lower()
            if (not library and path == root / "launch.swf") or (ext != ".swf" and (library or not assets_dir or ext not in TYPES)):
                continue
            if linked(path) or not path.is_file():
                continue
            result[(rel / name).as_posix()] = digest(path)
            if progress and len(result) % 32 == 0:
                progress(len(result), name)
    if library and not result:
        raise ValueError("没有找到 SWF。请选择解压后的游戏或素材文件夹。")
    return result


def _invalid_number(_):
    raise ValueError("Invalid JSON number")


def seed_save(source: Path, target: Path):
    """A save is per game. It never enters the movie cache or replaces a user save."""
    dest = target / "data/user/bvnsave.sav"
    try:
        if dest.exists() or not source.is_file():
            return
        if not plain(source) or source.stat().st_size > SAVE_LIMIT:
            raise ValueError
        with source.open("rb") as handle:
            data = handle.read(SAVE_LIMIT + 1)
        if len(data) > SAVE_LIMIT:
            raise ValueError
        obj = json.loads(data.decode("utf8"), parse_constant=_invalid_number)
        if not (isinstance(obj, dict) and isinstance(obj.get("id"), str)
                and obj["id"].lower().startswith("bvn") and isinstance(obj.get("config"), dict)):
            raise ValueError
        if any(not plain(p) for p in (target / "data", dest.parent, dest)):
            raise ValueError
        dest.parent.mkdir(exist_ok=True)
        with dest.open("xb") as handle:
            try:
                handle.write(data)
                handle.flush()
            except OSError:
                handle.close()
                dest.unlink(missing_ok=True)
                raise
    except FileExistsError:
        pass
    except (ValueError, OSError, RecursionError):
        print("原存档无法安全导入，保留当前游戏设置。", flush=True)


def pack_images(package: Path, files):
    """Group the small, loose images for sequential read-ahead during boot."""
    urls = [name for name in sorted(files)
            if name.lower().endswith((".png", ".jpg", ".jpeg", ".gif"))][:8192]
    if not urls:
        return
    folder = package / "data/gfxpack"
    part = None
    try:
        with tempfile.NamedTemporaryFile(dir=folder, delete=False) as handle:
            part = Path(handle.name)
            offset = 16 + sum(20 + len(url.encode("utf8")) for url in urls)
            handle.seek(offset)
            header = bytearray(struct.pack("<8sII", b"BVNIMG02", len(urls), offset))
            remaining = 32 << 20
            for url in urls:
                image = b""
                path = package / "content" / url
                stat = path.stat()
                if 0 < stat.st_size <= min(remaining, 12 << 20):
                    with path.open("rb") as source:
                        image = source.read(stat.st_size)
                    remaining -= len(image)
                key = url.encode("utf8")
                stamp = stat.st_mtime_ns // 100 + 116444736000000000
                header.extend(struct.pack("<IIQI", len(key), len(image), stamp, zlib.crc32(image)))
                header.extend(key)
                handle.write(image)
            handle.seek(0)
            handle.write(header)
        part.replace(folder / "portraits.bvi")
        part = None
    except (OSError, struct.error):
        # Optional cache. The game still has every original image.
        pass
    finally:
        if part:
            part.unlink(missing_ok=True)
