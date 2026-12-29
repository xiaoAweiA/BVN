"""Resolve FighterTester music and sound keys against one imported inventory.

The importer chooses a single priority pack for shared menu sounds. Combat
tracks are resolved in the inventory of the fighter, assist or map itself.
No file is opened and no URL outside the supplied inventory is constructed.
"""
from __future__ import annotations

from math import isfinite


def _relative(value):
    path = value.strip().replace("\\", "/")
    while path.startswith("./"):
        path = path[2:]
    if path[:7].casefold() == "assets/":
        path = path[7:]
    if ":" in path or "\0" in path or any(p in ("", ".", "..") for p in path.split("/")):
        return ""
    return path


def _mp3(value):
    path = _relative(value)
    name = path.rsplit("/", 1)[-1]
    if not name or name.casefold() == ".mp3":
        return ""
    if "." not in name:
        return path + ".mp3"
    return path if name.casefold().endswith(".mp3") else ""


def _find(paths, candidates):
    # Exact hits dominate for large packs. Resolve case-only differences if
    # they identify a unique file. Never choose the first of two homonyms.
    folded = None
    for key in dict.fromkeys(candidates):
        if not key:
            continue
        if key in paths:
            return key
        if folded is None:
            folded = {}
            for path in paths:
                lowered = path.casefold()
                folded[lowered] = path if lowered not in folded else None
        match = folded.get(key.casefold())
        if match:
            return match
    return None


def normalize_track(unit, role, paths, changes):
    """Rewrite a unit's bgm URL in place. Keep the original percentage."""
    for track in unit.findall("bgm"):
        url = track.get("url", "")
        context = [role, unit.get("id", ""), url]
        rate = track.get("rate")
        if rate is not None:
            try:
                probability = float(rate)
            except ValueError:
                probability = 0
            if not isfinite(probability) or probability <= 0:
                unit.remove(track)
                changes.append(["music-disabled", *context, rate])
                continue

        path = _mp3(url)
        candidates = [path]
        # Legacy packs sometimes double "assets/bgm" or retain an obsolete
        # subfolder. Do not search unrelated map folders for a same-name file.
        if path and (path.casefold().startswith("bgm/") or "/" not in path):
            candidates.append("bgm/" + path.rsplit("/", 1)[-1])
        resolved = _find(paths, candidates)
        if resolved is None:
            unit.remove(track)
            changes.append(["music-missing", *context])
            continue
        if resolved != _relative(url):
            changes.append(["music-path", *context, resolved])
        track.set("url", paths[resolved])


def _preload_candidates(group, name, author):
    # KyoSoundLoader looks up the *stem* of the built-in URL. Old sound
    # folders omit the se_ prefix. This rule does not apply to music.
    names = [name]
    if group == "sound" and name.startswith("se_"):
        names.append(name[3:])
    wanted = {n.casefold() for n in names}
    folders = ("bgm",) if group == "bgm" else ("sound", "sounds", "sfx")
    if author is not None:
        for tag in folders:
            for source in author.findall(tag):
                directory = source.get("path", tag).strip().replace("\\", "/").rstrip("/")
                for item in source.findall("item"):
                    text = (item.text or "").strip()
                    if not text:
                        continue
                    path = _mp3(directory + "/" + text)
                    if path.rsplit("/", 1)[-1].casefold() in wanted:
                        yield path
                for candidate in names:
                    yield _mp3(directory + "/" + candidate)
    for directory in folders:
        for candidate in names:
            yield directory + "/" + candidate


def preload_audio(builtin, author, paths, changes):
    """Return built-in URL -> registered mod URL aliases for shared sounds.

    Keep the stock XML keys in place. Missing entries are intentionally left
    unaliased so the host's ordinary built-in loader supplies the same name.
    """
    aliases = {}
    for group in ("bgm", "sound"):
        for source in builtin.findall(group):
            directory = _relative(source.get("path", group).rstrip("/\\")) or group
            source.set("path", "assets/" + directory)
            for item in source.findall("item"):
                name = (item.text or "").strip()
                if not name:
                    continue
                item.text = name
                key = "assets/" + directory + "/" + name
                found = _find(paths, _preload_candidates(group, name, author))
                if found is None:
                    changes.append(["builtin-" + group, name])
                else:
                    aliases[key] = paths[found]
                    changes.append(["preload-alias", key, paths[found]])
    return aliases
