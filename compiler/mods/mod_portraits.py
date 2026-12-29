"""Reuse unambiguous local portrait artwork for an identical loose movie."""
from __future__ import annotations

from collections import defaultdict
import hashlib
import json
from pathlib import Path
import re
import xml.etree.ElementTree as ET


def picture_name(value):
    if not re.fullmatch(r"[0-9a-f]{64}\.(?:png|jpg|jpeg)", value):
        raise ValueError("invalid portrait cache name")
    return value


def portrait_urls(data, cache):
    for name in data.get("portraits", []):
        picture_name(name)
        yield "assets/cached_faces/" + name, cache / "portraits" / name


def active_portraits(cache):
    """Use the active pack only. Names are display text, never lookup keys."""
    def resolve(marker):
        name = marker.read_text("ascii").strip()
        if not re.fullmatch(r"[0-9a-f]{24}", name):
            raise ValueError("invalid profile ID")
        return cache / "profiles" / name
    folder = resolve(resolve(cache / "active.txt") / "catalog.txt")
    data = json.loads((folder / "profile.json").read_bytes())
    root = Path(data["source"]).resolve(strict=True)
    existing = dict(portrait_urls(data, cache))
    faces = defaultdict(set)
    for role in ("fighter", "assistant"):
        for unit in ET.parse(folder / "config" / (role + ".xml")).getroot():
            movie, face = unit.find("file"), unit.find("face")
            if movie is None or face is None:
                continue
            digest = data["movies"].get(movie.get("url"))
            if not digest:
                continue
            for attr in ("cls", "big_cls", "bar_cls", "win_cls"):
                url = face.get(attr, "")
                if not url or url.casefold() in ("random", "assets/face/random.png"):
                    continue
                if url in existing:
                    path = existing[url]
                elif url in data["files"]:
                    path = (root / data["files"][url]).resolve()
                    path.relative_to(root)
                else:
                    continue
                if path.suffix.casefold() in (".png", ".jpg", ".jpeg"):
                    faces[role, digest, attr].add(path)
    return {key: next(iter(paths)) for key, paths in faces.items() if len(paths) == 1}


class PortraitCache:
    """Copy only the requested, unmodified files, with no links outside the cache."""
    def __init__(self, cache, store):
        self.cache = cache
        self.store = store
        self.index = None
        self.names = set()

    def lookup(self, role, digest, attr):
        try:
            if self.index is None:
                self.index = {}
                self.index = active_portraits(self.cache)
            path = self.index.get((role, digest, attr))
            if not path or not path.is_file() or path.stat().st_size > 16 * 1024 * 1024:
                return None
            data = path.read_bytes()
            if not data.startswith((b"\x89PNG\r\n\x1a\n", b"\xff\xd8\xff")):
                return None
            name = picture_name(hashlib.sha256(data).hexdigest() + path.suffix.casefold())
            target = self.cache / "portraits" / name
            if not target.exists() or target.read_bytes() != data:
                self.store(target, data)
            self.names.add(name)
            return "assets/cached_faces/" + name
        except (OSError, ValueError, KeyError, TypeError, ET.ParseError):
            # A previous import may have been moved or deleted.
            return None
