"""Import a local BVN assets directory without modifying it or the built-in game.

Only the six configuration XMLs and an inventory are adapted. All SWFs, images
and audio continue to be read from the chosen directory. Generated native code
and graphics live in the project's cache, never next to the imported files.

Use --library --available --check --no-activate to assemble a verified subset
from existing cache files. Its skipped.json report is separate from the profile
ID. An empty subset writes available-skipped.json in the cache and exits with
an error. Use --skipped PATH to choose a report location in either case.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import sys
import xml.etree.ElementTree as ET

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from compiler.mods.mod_catalog import PortraitIndex, previous_artwork, grid
from compiler.mods.mod_interfaces import missing_entry
from compiler.mods.mod_loose import profile as loose_profile
from compiler.mods.mod_portraits import PortraitCache
from compiler.mods.mod_library import assemble, assets_root, scan_index, source_file

from compiler import ROOT
CACHE = ROOT / "data/mod_cache"
CONFIG = ("fighter", "assistant", "map", "mission", "select", "preload")
BUILTIN = ROOT / "reference/swf_output_344/extracted/swf_output/assets"
TYPES = {".xml", ".swf", ".png", ".jpg", ".jpeg", ".mp3", ".wav", ".gif"}
VERSION = 1

def store(path, payload):
    path.parent.mkdir(parents=True, exist_ok=True)
    temp = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    temp.write_bytes(payload)
    os.replace(temp, path)


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def parse(path):
    raw = path.read_bytes()
    if len(raw) > 4 * 1024 * 1024 or b"<!DOCTYPE" in raw.upper():
        raise ValueError(f"Unsupported configuration: {path.name}")
    try:
        return ET.fromstring(raw)
    except (UnicodeError, ET.ParseError, LookupError, ValueError):
        return ET.fromstring(raw.decode("gb18030"))


def asset_url(name):
    name = name.strip().replace("\\", "/")
    if name.startswith("./"):
        name = name[2:]
    if not name.startswith("assets/") or ":" in name or any(p in ("", ".", "..") for p in name.split("/")):
        raise ValueError(f"Invalid local asset URL: {name!r}")
    return name


def inventory(source):
    found = {}
    movies = {}
    for path in sorted(source.rglob("*")):
        if path.suffix.lower() not in TYPES or not path.is_file():
            continue
        path.resolve().relative_to(source)
        url = asset_url("assets/" + path.relative_to(source).as_posix())
        found[url] = url[7:]
        if path.suffix.lower() == ".swf":
            movies[url] = digest(path)
    return found, movies


def normalize(source, assets, catalog=False, movies=None, pages=None):
    docs, changes = {}, []
    for name in CONFIG:
        p = source / "config" / (name + ".xml")
        if name == "assistant" and not p.is_file():
            p = p.with_name("assist.xml")
        if not p.is_file() and name in ("mission", "preload"):
            p = ROOT / "reference/swf_output_344/extracted/swf_output/assets/config" / (name + ".xml")
        doc = parse(p)
        doc.tag = name + "_config"
        docs[name] = doc
    names = {k.casefold(): k for k in assets}

    def find(url):
        return names.get(url.casefold())

    def alias(key, target):
        assets[key] = assets[target]
        names[key.casefold()] = key

    for doc in docs.values():
        for node in doc.iter():
            node.tail = None
            if node.text:
                node.text = node.text.strip() or None
            for key, val in node.attrib.items():
                if not val or not key.endswith("url"):
                    continue
                url = asset_url(val)
                actual = find(url)
                if not actual and node.tag == "bgm":
                    fixed = find("assets/bgm/" + url.rsplit("/", 1)[-1])
                    if fixed:
                        changes.append(["music-path", url, fixed])
                        actual = fixed
                node.set(key, actual or url)

    # The shipped FighterVO reads cls, big_cls, bar_cls and win_cls. Its
    # BitmapAssetLoader already knows how to load a PNG/JPEG URL as a class key.
    for role in ("fighter", "assistant"):
        for face in docs[role].iter("face"):
            for prefix in ("", "big_", "bar_", "win_"):
                url = face.get(prefix + "url")
                if url:
                    face.set(prefix + "cls", url)

    prior = previous_artwork(CACHE, source, movies) if catalog and movies else {}
    portraits = PortraitIndex(docs, find, prior)

    # Older packs list a few units in selection/mission data only. Recover
    # missing entries only when the files for the same ID actually exist.
    map_music = next((x.get("url") for x in docs["map"].iter("bgm") if find(x.get("url", ""))), None)
    for role, group, folders in (("fighter", "char_list", ["fighter"]),
                                 ("assistant", "assist_list", ["fighter/fz", "fighter/assist", "fighter/assistant"]),
                                 ("map", None, ["map"])):
        root = docs[role]
        ids = {e.get("id") for e in root}
        if len(ids) != len(root) or None in ids:
            raise ValueError(f"Duplicate or missing IDs in {role}.xml")
        required = set()
        if group:
            for item in docs["select"].findall(group + "/row/item"):
                required.update(filter(None, (item.text or "").split(",")))
                required.update(filter(None, (item.get("more") or "").split(",")))
        mission_key = "assister" if role == "assistant" else role
        for step in docs["mission"].iter("stage"):
            required.update(filter(None, step.get(mission_key, "").split(",")))
        existing = {f.get("url") for f in root.iter("file")}
        seen_hashes = {movies[u] for u in existing if movies and u in movies}
        for folder in folders:
            for url in sorted(assets):
                if not url.lower().endswith(".swf") or url.rsplit("/", 1)[0] != "assets/" + folder:
                    continue
                unit = url.rsplit("/", 1)[-1][:-4]
                if not catalog and unit not in required:
                    continue
                if url in existing:
                    continue
                if catalog and (unit in ids or unit not in required) and movies and movies[url] in seen_hashes:
                    continue
                if catalog and role != "map" and (unit in ids or unit not in required):
                    reason = missing_entry(source / assets[url], role)
                    if reason:
                        changes.append(["unsupported-" + role, unit, url, reason])
                        continue
                if unit in ids:
                    if not catalog:
                        continue
                    # Distinguish different SWFs that have the same basename
                    # in the assist and fz folders. Never shadow a configured ID.
                    unit = unit + "__" + folder.rsplit("/", 1)[-1]
                    if unit in ids:
                        continue
                if role == "map":
                    pic = find(f"assets/map/{unit}.png") or find(f"assets/map/{unit}.jpg")
                    if not pic:
                        continue
                    entry = ET.SubElement(root, "map", id=unit, name=unit)
                    ET.SubElement(entry, "file", url=url)
                    ET.SubElement(entry, "img", url=pic)
                    if map_music:
                        ET.SubElement(entry, "bgm", url=map_music)
                else:
                    portrait = url.rsplit("/", 1)[-1][:-4]
                    pic = portraits.image(portrait, (movies or {}).get(url), infer=catalog)
                    if pic and not find(f"assets/face/{portrait}.png"):
                        changes.append(["portrait-fallback", unit, pic])
                    if not pic:
                        continue
                    fighter = ET.SubElement(root, "fighter", id=unit, name=unit, comic_type="0")
                    file = ET.SubElement(fighter, "file", url=url)
                    if role == "fighter":
                        file.set("startFrame", "1")
                    face = ET.SubElement(fighter, "face", cls=pic)
                    for key, suffix in (("big_cls", "_b"), ("bar_cls", "_m"), ("win_cls", "_w")):
                        if role == "fighter" or key == "big_cls":
                            face.set(key, portraits.variant(pic, suffix))
                changes.append(["inferred-" + role, unit, url])
                ids.add(unit)
                if movies:
                    seen_hashes.add(movies[url])
        for unit in sorted(required - ids):
            changes.append(["unresolved-" + role, unit])
    for role in ("fighter", "assistant", "map"):
        for unit in docs[role]:
            file = unit.find("file")
            if file is not None and not find(file.get("url", "")):
                raise ValueError(f"Missing {role} SWF: {file.get('url')}")
            bgm = unit.find("bgm")
            if bgm is not None and not find(bgm.get("url", "")):
                replacement = map_music if role == "map" else None
                changes.append(["music-fallback", role, unit.get("id"), bgm.get("url"), replacement])
                if replacement:
                    bgm.set("url", replacement)
                else:
                    unit.remove(bgm)

    # Preserve the AS3 event names even when an old sound folder uses "step1".
    sound = docs["preload"].find("sound")
    if sound is None:
        sound = ET.SubElement(docs["preload"], "sound")
    old_folder = sound.get("path", "assets/sound").rstrip("/")
    sound.set("path", "assets/sound")
    entries = set()
    for item in sound.findall("item"):
        if not item.text:
            continue
        entries.add(item.text)
        target = find(old_folder + "/" + item.text)
        if target:
            alias("assets/sound/" + item.text, target)
    for filename in ("se_hit1.mp3","se_hit2.mp3","se_step1.mp3","se_step2.mp3","se_step3.mp3"):
        if filename in entries:
            continue
        key = "assets/sound/" + filename
        target = find(old_folder + "/" + filename[3:])
        if target:
            alias(key, target)
        if not find(key):
            changes.append(["builtin-sound", filename])
        ET.SubElement(sound, "item").text = filename

    def eligible(role, group):
        by_id = {e.get("id"): e for e in docs[role] if e.find("file") is not None}
        preferred = [el.text for el in docs["select"].findall(group + "/row/item") if el.text in by_id]
        return list(dict.fromkeys(preferred + list(by_id)))
    fighters = eligible("fighter", "char_list")
    assists = eligible("assistant", "assist_list")
    maps = [e.get("id") for e in docs["map"] if e.find("file") is not None]
    if not fighters or not assists or not maps:
        raise ValueError("At least one fighter, assist and map are required")
    first = lambda arr: (arr * 2)[:2]
    defaults = first(fighters) + first(assists) + [maps[0]]
    if catalog:
        # Keep the author's first selections and append the other IDs to a
        # second panel. Only the alternate profile gets this generated grid.
        for role, group in (("fighter", "char_list"), ("assistant", "assist_list")):
            order = eligible(role, group)
            order.extend(e.get("id") for e in docs[role] if e.get("id") == "random")
            grid(docs, group, order, pages if pages is not None else {})
    return docs, changes, defaults


def write_profile(source, catalog=False, *, files=None):
    assets, movies = files or inventory(source)
    assets = assets.copy()
    if not movies:
        raise ValueError(f"No SWF files in {source}")
    pages = {}
    docs, changes, defaults = normalize(source, assets, catalog, movies, pages)
    data = {
        "version": VERSION, "source": source.as_posix(), "files": assets,
        "movies": movies, "changes": changes, "training": defaults,
        "counts": {key: len(doc.findall("*/file")) for key, doc in docs.items() if key in ("fighter","assistant","map")},
    }
    if pages:
        data["pages"] = pages
    return store_profile(docs, data)


def store_profile(docs, data):
    movies = data["movies"]
    changes = data["changes"]
    xml = {key: ET.tostring(value, encoding="utf-8", xml_declaration=True) for key, value in docs.items()}
    payload = json.dumps(data, ensure_ascii=False, indent=1, sort_keys=True).encode("utf-8")
    profile = hashlib.sha256(payload + b"".join(xml.values())).hexdigest()[:24]
    folder = CACHE / "profiles" / profile
    for key, value in xml.items():
        store(folder / "config" / (key + ".xml"), value)
    store(folder / "profile.json", payload)
    if data.get("library"):
        from compiler.mods.mod_library import portrait_pages
        hints = portrait_pages(docs, data)
        store(folder / "portraits.json", json.dumps(hints, ensure_ascii=False).encode("utf-8"))
    print(f"profile={profile} movies={len(movies)} unique={len(set(movies.values()))} counts={data['counts']}",flush=True)
    for row in changes:
        print(*row,flush=True)
    return profile, data


def with_children(data):
    from compiler.mods.mod_embedded import dependencies, read_index
    parents = dependencies(read_index(CACHE), data["movies"].values())
    if not parents:
        return data, parents
    movies = dict(data["movies"])
    present = set(movies.values())
    movies.update(("@embedded/" + sha, sha) for sha in sorted(parents) if sha not in present)
    return dict(data, movies=movies), parents


def prepare_movies(source, data, jobs, *, compact):
    from compiler.mods.mod_graphics import prepare_graphics
    from compiler.mods.mod_aot import prepare_aot
    jobs = max(1, min(jobs, 8))
    # All builders use the same allowlist, even with multiple source trees.
    unique = {}
    for url, sha in data["movies"].items():
        unique.setdefault(sha, source_file(data, data["files"][url]))
    from compiler.mods.mod_embedded import prepare
    for sha, path in prepare(CACHE, unique, store).items():
        unique.setdefault(sha, path)
    scripts = prepare_aot(source, CACHE / "aot", jobs=jobs, inventory=unique)
    graphics = prepare_graphics(source, CACHE / "gfxpack", jobs=jobs, inventory=unique, compact=compact)
    return scripts, graphics


def unavailable_movies(source, data, args):
    """Audit each distinct movie, including the files published by this build."""
    from compiler.avm2.abc_parser import AbcError
    from compiler.mods.mod_textures import prepare_atlases
    import lzma
    import struct
    import zlib

    failed = {}
    if not args.check:
        scripts, graphics = prepare_movies(source, data, args.jobs, compact=True)
    roots = set(data["movies"].values())
    data, parents = with_children(data)
    for url, sha in data["movies"].items():
        try:
            if not args.check and graphics.get(sha) != "mod_" + sha[:24]:
                raise ValueError("Graphics preparation failed")
            verify_cache(source, dict(data, movies={url: sha}), audit=True,
                         compiled=None if args.check else scripts)
        except (OSError, ValueError, RuntimeError, AbcError, IndexError, OverflowError,
                struct.error, lzma.LZMAError, zlib.error) as exc:
            failed[sha] = str(exc) or type(exc).__name__
    good = {url: sha for url, sha in data["movies"].items() if sha not in failed}
    if good:
        missing = set(prepare_atlases(ROOT, dict(data, movies=good), verify=args.check, errors=failed))
        for sha in good.values():
            if "mod_" + sha[:24] in missing:
                failed[sha] = "Missing or corrupt texture atlas"
    for child, owners in parents.items():
        if child in failed:
            for owner in owners:
                failed.setdefault(owner, f"Embedded SWF {child} unavailable: {failed[child]}")
    return {key: reason for key, reason in failed.items() if key in roots}


def available_library(packs, args):
    """Discard failed digests before resolving duplicate IDs and form slots."""
    from copy import copy
    packs = list(packs)
    candidates = {meta["sha"] for p in packs for meta in p.meta.values()}
    checked, failed = set(), {}
    while True:
        # Assembly appends diagnostics to each pack. Keep only the final pass
        # in the profile hash, exactly as in a normal single-pass assembly.
        mounts = [copy(p) for p in packs]
        for p in mounts:
            p.changes = p.changes.copy()
        docs, data = assemble(mounts, BUILTIN, CONFIG, parse, ready=candidates)
        pending = {}
        for url, sha in data["movies"].items():
            if sha in failed:
                raise ValueError(f"Rejected movie still referenced by {url}")
            if sha not in checked:
                pending.setdefault(sha, url)
        if not pending:
            break
        # A failed winner can uncover a different SWF with the same basename
        # and size. Prepare only newly selected movies, once per digest.
        movies = {url: sha for sha, url in pending.items()}
        errors = unavailable_movies(packs[0].root, dict(data, movies=movies), args)
        if not errors:
            break
        checked.update(pending)
        failed.update(errors)
        candidates.difference_update(errors)

    skipped = []
    for pack in packs:
        for path, meta in pack.meta.items():
            sha = meta["sha"]
            if sha in failed:
                skipped.append(dict(url=pack.paths[path], sha=sha, reason=failed[sha]))
        for row in pack.changes:
            if row[0] == "invalid-swf":
                _, _, path, reason = row
                try:
                    sha = digest(pack.root / path)
                except OSError:
                    sha = None
                skipped.append(dict(url=pack.paths[path], sha=sha, reason=reason or "Invalid SWF"))
    return docs, data, skipped


def report_skipped(skipped, path):
    store(path, json.dumps(skipped, ensure_ascii=False, indent=2).encode("utf-8"))
    print(f"[library] skipped={len(skipped)} report={path}", flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("assets", type=Path)
    ap.add_argument("sources", nargs="*", type=Path, help="more complete packs to merge into a library")
    ap.add_argument("--library", action="store_true", help="register all playable roles in a paged multi-pack roster")
    ap.add_argument("--available", action="store_true",
                    help="for --library, mount only verified SWFs and report skipped files")
    ap.add_argument("--skipped", type=Path, help="JSON report path for --available")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--catalog", action="store_true", help="also register unlisted files with matching artwork")
    ap.add_argument("--draft", action="store_true", help="generate the config only, do not switch active profile")
    ap.add_argument("--check", action="store_true", help="validate a prepared cache without rebuilding")
    ap.add_argument("--no-activate", action="store_true", help="build without changing the default mod")
    ap.add_argument("--result", type=Path, help="write the validated profile ID for the launcher")
    args = ap.parse_args()
    if args.available and (not args.library or args.draft):
        ap.error("--available requires --library and cannot be combined with --draft")
    if args.skipped:
        if not args.available:
            ap.error("--skipped requires --available")
        args.skipped = args.skipped.resolve()
        if (args.skipped in (CACHE / "library.txt", CACHE / "active.txt")
                or args.result and args.skipped == (ROOT / args.result).resolve()):
            ap.error("choose a separate --skipped report file")
    source = args.assets.resolve(strict=True)
    sources = [source] + [p.resolve(strict=True) for p in args.sources]
    if source.is_file() and source.suffix.casefold()!=".swf":
        ap.error("choose a SWF or an assets directory")
    os.chdir(ROOT)
    # A manifest archive is already a complete library. Importing it as a
    # loose folder would eagerly compile thousands of unrelated movies.
    if any((p / "清单/人物SWF明细.csv").is_file() for p in sources):
        if len(sources) != 1 or args.check or args.available or args.catalog:
            ap.error("Import a single CSV archive without --check, --available or --catalog")
        from compiler import mod_archive
        previous = CACHE / "library.txt"
        reuse = previous.read_text("ascii").strip() if previous.is_file() else ""
        if (len(reuse) != 24 or any(ch not in "0123456789abcdef" for ch in reuse)
                or not (CACHE / "profiles" / reuse / "profile.json").is_file()):
            reuse = None
        records = mod_archive.scan(source, min(8, max(1, args.jobs)))
        profile = mod_archive.publish(source, records, reuse=reuse,
                                      activate=not (args.no_activate or args.draft))
        if args.result and not args.draft:
            store(args.result, (profile+"\n").encode("ascii"))
        return
    if source.is_dir():
        try:
            source = assets_root(source)
        except ValueError:
            pass  # A loose folder need not contain a config.
    loose = not (source / "config/fighter.xml").is_file()
    multi = args.library or len(sources)>1
    if not loose and not multi:
        # A phone build may use a deeper assets/assets directory, nested
        # character folders, a multipage panel, or unprefixed file URLs.
        multi = ((source/"fighter/char").is_dir() or (source/"fighter/辅助").is_dir() or
                 (source/"config/select.xml").is_file() and
                 parse(source/"config/select.xml").find("char_list/page") is not None)
    if multi:
        roots = list(dict.fromkeys(assets_root(p) for p in sources))
        source = roots[0]
        packs = scan_index(roots, CACHE, parse, store)
        if args.available:
            docs, data, skipped = available_library(packs, args)
            if not data["movies"]:
                report_skipped(skipped, args.skipped or CACHE / "available-skipped.json")
                raise ValueError("No verified playable SWF in the chosen asset trees")
        else:
            docs, data = assemble(packs, BUILTIN, CONFIG, parse)
        profile, data = store_profile(docs, data)
        if not data["movies"]:
            raise ValueError("No playable SWF discovered in the chosen asset trees")
        if args.available:
            report_skipped(skipped, args.skipped or CACHE / "profiles" / profile / "skipped.json")
    elif loose:
        docs, data = loose_profile(source, BUILTIN, CONFIG, parse, portraits=PortraitCache(CACHE, store))
        source = Path(data["source"])
        profile, data = store_profile(docs, data)
    else:
        files = inventory(source)
        profile, data = write_profile(source, args.catalog, files=files)
    if args.draft:
        return
    if any(row[0].startswith("unresolved-") for row in data["changes"]):
        raise ValueError("Unresolved references in character selection or mission data")
    if not args.available:
        if not args.check:
            prepare_movies(source, data, args.jobs, compact=multi)
        data, _ = with_children(data)
        verify_cache(source, data, audit=args.check)
        from compiler.mods.mod_textures import prepare_atlases
        pending = prepare_atlases(ROOT, data, verify=args.check)
        if multi and args.check and pending:
            raise ValueError(f"Missing or corrupt texture atlases ({len(pending)}): {', '.join(pending[:6])}")
    expanded = profile
    if not args.catalog and not loose and not multi:
        expanded, _ = write_profile(source, True, files=files)
    store(CACHE / "profiles" / profile / "catalog.txt", (expanded+"\n").encode("ascii"))
    if not args.no_activate:
        store(CACHE / ("library.txt" if multi else "active.txt"), (profile+"\n").encode("ascii"))
    if args.result:
        store(args.result, (profile+"\n").encode("ascii"))
    print(f"Ready. Verified profile {profile}.", flush=True)


def verify_cache(source, data, *, audit=False, compiled=None):
    from compiler.mods import mod_bundle
    from compiler.avm2.abc_parser import iter_swf_abc
    from compiler.mods.mod_aot import _complete
    from compiler.mods.mod_graphics import _cached
    checked = set()
    for url, sha in data["movies"].items():
        if sha in checked:
            continue
        checked.add(sha)
        name = "mod_" + sha[:24]
        if not _cached(CACHE / "gfxpack", name, sha):
            raise ValueError(f"Wrong graphics package for {url}")
        if audit:
            archive = CACHE / "gfxpack" / ("gfxpack_" + name + ".zip")
            if archive.is_file() and not mod_bundle.current(archive,json.loads(archive.with_suffix(".json").read_bytes()),verify=True):
                raise ValueError(f"Invalid texture archive for {url}")
        if url == "@embedded/" + sha:
            from compiler.mods.mod_embedded import source_path
            path = source_path(CACHE, sha)
            if digest(path) != sha:
                raise ValueError(f"Embedded SWF content mismatch for {url}")
        else:
            path = source_file(data, data["files"][url])
        if (compiled is None or compiled.get(sha) == name) and _complete(
                CACHE / "aot", name, sha, source=path):
            continue
        if iter_swf_abc(path.read_bytes()):
            raise ValueError(f"Wrong script package for {url}")


if __name__ == "__main__":
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="replace")
    main()
