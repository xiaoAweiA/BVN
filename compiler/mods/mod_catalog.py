"""Build optional portrait and paging metadata from a pack, never from a roster."""
from __future__ import annotations

from collections import defaultdict
import json
import math
from pathlib import Path
import re
import xml.etree.ElementTree as ET


def artwork_key(value):
    value = value.casefold()
    for suffix in ("（辅助）", "(辅助)", "_old"):
        value = value.removesuffix(suffix)
    return value


def previous_artwork(cache: Path, source: Path, movies: dict) -> dict:
    """Migrate image associations from an existing import of these exact SWFs.

    A localized filename can have no linguistic relation to its portrait. The
    old catalog is only a hint, never a source of files or controller names.
    """
    try:
        def profile(identifier):
            if not re.fullmatch(r"[0-9a-f]{24}", identifier):
                raise ValueError("invalid profile name")
            return cache / "profiles" / identifier
        current = profile((cache / "active.txt").read_text("ascii").strip())
        catalog = profile((current / "catalog.txt").read_text("ascii").strip())
        old = json.loads((catalog / "profile.json").read_bytes())
        if old.get("source") != source.as_posix():
            return {}
        entries = [r for r in old["changes"] if len(r) >= 3]
        by_id = {unit: url for action, unit, url, *_ in entries
                 if action in ("inferred-fighter", "inferred-assistant")}
        return {movies[by_id[unit]]: path for action, unit, path, *_ in entries
                if action == "portrait-fallback" and unit in by_id and
                by_id[unit] in movies and movies[by_id[unit]] == old["movies"].get(by_id[unit])
                and isinstance(path, str) and path.casefold().startswith("assets/face/")
                and path.casefold() != "assets/face/random.png"}
    except (ValueError, TypeError, KeyError, OSError):
        return {}


class PortraitIndex:
    """An explicit entry or a unique name in the author's XML outranks a hint."""
    def __init__(self, docs, find, prior=None):
        self.find = find
        self.prior = prior or {}
        self.index = defaultdict(set)
        for role in ("fighter", "assistant"):
            for entry in docs[role]:
                face = entry.find("face")
                if face is None:
                    continue
                path = find(face.get("url") or face.get("cls") or "")
                if not path:
                    continue
                names = {entry.get("name",""), entry.get("id","")}
                names.update(re.split(r"[·・]",entry.get("name","")))
                for name in names:
                    if name:
                        self.index[artwork_key(name)].add(path)

    def image(self, name, digest, *, infer):
        for key in dict.fromkeys([name, artwork_key(name)] if infer else [name]):
            for suffix in ("", "_1"):
                for ext in (".png",".jpg",".jpeg"):
                    path = self.find(f"assets/face/{key}{suffix}{ext}")
                    if path:
                        return path
        if not infer:
            return None
        matches = self.index[artwork_key(name)]
        if len(matches) == 1:
            return next(iter(matches))
        return self.find(self.prior.get(digest, "")) or self.find("assets/face/random.png")

    def variant(self, path, suffix):
        prefix, ext = path.rsplit(".", 1)
        if prefix.endswith("_1"):
            num = {"_b": "2", "_m": "3", "_w": "4"}[suffix]
            found = self.find(prefix[:-1] + num + "." + ext)
            if found:
                return found
        return self.find(prefix + suffix + "." + ext) or path


def grid(docs, group, order, pages):
    """Only place one screen's worth of cells. The AS3 models keep all IDs."""
    panel = docs["select"].find(group)
    for child in list(panel):
        panel.remove(child)
    layout = docs["select"].find("stage_setting/layout")
    def dimension(name, default):
        if layout is None:
            return default
        try:
            value = float(layout.get(name, default))
            return value if math.isfinite(value) else default
        except ValueError:
            return default
    # Stock select cells are 50 x 50 with a border. Preserve the author's
    # margins and leave the selected-character strip outside the grid.
    w = dimension("width", 800) - dimension("left", 0) - dimension("right", 0)
    h = dimension("height", 600) - dimension("top", 0) - dimension("bottom", 80)
    cols = max(1, min(14, int(w / 54)))
    rows = max(1, min(9, int(h / 54)))
    capacity = rows * cols
    width = max(1, min(cols, math.ceil(math.sqrt(len(order) * 1.5))))
    if len(order) > capacity:
        # Balance pages so the last one needs at most one hidden slot.
        count = (len(order)+capacity-1)//capacity
        size = (len(order)+count-1)//count
        width = min(cols, max(math.ceil(size / rows), math.ceil(math.sqrt(size * 1.5))))
        pages[group] = dict(columns=width, size=size, ids=order)
        order = order[:size]
    elif len(order) > width * rows:
        width = math.ceil(len(order)/rows)
    for i in range(0, len(order), width):
        row = ET.SubElement(panel, "row")
        for j in range(i, i + width):
            ET.SubElement(row, "item").text = order[j] if j < len(order) else None
