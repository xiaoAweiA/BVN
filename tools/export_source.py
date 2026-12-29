"""Make a deterministic source archive from explicit source trees only."""
from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import re
import tempfile
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

ROOT = Path(__file__).resolve().parents[1]
FILES = (".gitattributes", ".gitignore", "README.md", "requirements.txt", "engine/CMakeLists.txt",
         "docs/MPL-2.0.txt", "engine/ui/anton-OFL.txt", "engine/ui/smiley-OFL.txt",
         "engine/ui/mashanzheng-OFL.txt")
# Only the unmodified redistributable menu assets. Local covers, imported
# graphics and other binary files are not part of a source distribution.
UI_ASSETS = {
    "engine/ui/Anton-Regular.ttf": "a4ba3a92350ebb031da0cb47630ac49eb265082ca1bc0450442f4a83ab947cab",
    "engine/ui/MaShanZheng-Regular.ttf": "6d2546bb189c732a8ca29af9e22457b152387d158aa459e4ac2ce1e51788b7fb",
    "engine/ui/SmileySans-Oblique.ttf": "b447d7e781f08bc95c4c9f23ba71ed2b8ebb639aa7184485c71c4ca5afcd25c4",
    "engine/ui/dry-ink.png": "ce9926ea92bfd6a331881c1e16ee5d4f85b0059140bc293ff2a16261cf1061d0",
    "engine/ui/stroke.png": "010fca9a099c279391f037fe899047f61d62f70d8a647be93216776f637bf223",
}
NATIVE = {".cpp", ".h", ".hpp", ".inl"}
TREES = {
    "engine/host": NATIVE | {".hlsl"},
    "engine/include": NATIVE,
    "engine/runtime": NATIVE,
    "engine/src": NATIVE,
    "engine/third_party": {".c", ".h", ".md", ".txt", ".3"},
    "compiler": {".py", ".as", ".asx"},
    "docs": {".md"},
    "tools/native": NATIVE,
    "tools/portable": {".py", ".cs", ".md"},
}
BUILD_SCRIPTS = ("tools/build_player.py", "tools/export_source.py")
PRIVATE = re.compile(rb"(?i)(?:[a-z]:[\\/]+(?:users|vs)[\\/]+|/users/[^/]+/downloads/|BEGIN [A-Z ]*PRIVATE KEY-----)")
IGNORE = {"__pycache__", ".venv", ".pytest_cache", ".git", "build", "out", "logs"}


def checked(path: Path) -> Path:
    absolute = path.resolve(strict=True)
    if path != absolute or not absolute.is_relative_to(ROOT):
        raise ValueError(f"Refusing a linked path: {path.name}")
    return absolute


def sources():
    for name in (*FILES, *BUILD_SCRIPTS):
        yield checked(ROOT / name)
    for name in UI_ASSETS:
        yield checked(ROOT / name)
    # Project-level terms are chosen separately from bundled component notices.
    for name in ("LICENSE", "LICENSE.md", "LICENSE.txt", "NOTICE", "NOTICE.md", "NOTICE.txt"):
        if (ROOT / name).is_file():
            yield checked(ROOT / name)
    for tree, extensions in TREES.items():
        for directory, children, names in os.walk(checked(ROOT / tree), followlinks=False):
            base = checked(Path(directory))
            children[:] = [child for child in children
                           if child not in IGNORE and not child.startswith(".")
                           and checked(base / child).is_dir()]
            for name in names:
                path = base / name
                notice = tree == "engine/third_party" and name in {"LICENSE", "README"}
                if not name.startswith(".") and (notice or path.suffix in extensions):
                    yield checked(path)


def export(target: Path) -> int:
    if target.suffix.lower() != ".zip":
        raise ValueError("Output must be a .zip file")
    target.parent.mkdir(parents=True, exist_ok=True)
    paths = sorted(sources())
    with tempfile.TemporaryDirectory(dir=target.parent) as stage:
        archive = Path(stage) / "source.zip"
        with ZipFile(archive, "x", compression=ZIP_DEFLATED) as out:
            for path in paths:
                name = path.relative_to(ROOT).as_posix()
                data = path.read_bytes()
                if name in UI_ASSETS:
                    if hashlib.sha256(data).hexdigest() != UI_ASSETS[name]:
                        raise ValueError(f"Unverified menu asset: {name}")
                elif b"\0" in data or PRIVATE.search(data):
                    raise ValueError(f"Binary contents or machine-local path in {name}")
                info = ZipInfo("BVN/" + name, (1980, 1, 1, 0, 0, 0))
                info.create_system = 3
                info.external_attr = 0o100644 << 16
                out.writestr(info, data, compress_type=ZIP_DEFLATED, compresslevel=9)
        with ZipFile(archive) as check:
            if check.testzip() is not None or len(check.namelist()) != len(paths):
                raise ValueError("Source archive did not pass verification")
        archive.replace(target)
    return len(paths)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, nargs="?")
    args = parser.parse_args()
    target = (args.output or ROOT / "dist" / "BVN-source.zip").absolute()
    count = export(target)
    print(f"{count} files -> {target}")
    print("SHA256", hashlib.sha256(target.read_bytes()).hexdigest())


if __name__ == "__main__":
    main()
