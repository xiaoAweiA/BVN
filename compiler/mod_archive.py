"""Import the CSV archive in place and build native modules on first use."""
from __future__ import annotations

import argparse
from collections import Counter, defaultdict
from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor
from contextlib import redirect_stdout, redirect_stderr
import csv
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import re
import struct
import sys
import tempfile
import traceback
import xml.etree.ElementTree as ET
import zlib

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from compiler import import_mod as mod
from compiler.mods.mod_interfaces import document_info
from compiler.mods.mod_library import assemble, source_file, PICTURES
from compiler.mods import mod_embedded


def table(root, name):
    with (root / "清单" / (name + ".csv")).open(encoding="utf-8-sig", newline="") as stream:
        yield from csv.DictReader(stream)


def entries(root):
    for kind, name in (("fighter", "人物SWF明细"), ("assistant", "辅助清单"), ("map", "地图清单")):
        for row in table(root, name):
            folder = row["folder"]
            names = [row["swf"]] if kind != "map" else [
                x for x in row["fileCrc"].split("|") if x.lower().endswith(".swf")]
            if not names:
                yield kind, row, None
            for name in names:
                path = root / folder / name
                if not name or not path.resolve().is_relative_to(root) or path.suffix.lower() != ".swf":
                    raise ValueError(f"Invalid archive path {path}")
                yield kind, row, path.relative_to(root).as_posix()


def inspect(job):
    root, kind, rel, crc = job
    d = dict(kind=kind, path=rel, crc=crc)
    try:
        path = root / rel
        before = path.stat()
        raw = path.read_bytes()
        after = path.stat()
        if before.st_mtime_ns != after.st_mtime_ns or before.st_size != len(raw):
            raise ValueError("Source changed while scanning")
        blocks = []
        info = document_info(raw, blocks=blocks)
        d.update(size=len(raw), sha=hashlib.sha256(raw).hexdigest(), actual="%08x" % zlib.crc32(raw),
                 document=info["document"], export=info["export"], roles=info["roles"],
                 blocks=len(blocks), methods=sum(b["bodies"] for b in blocks),
                 kids=sum(1 for _ in mod_embedded.children(raw)))
    except Exception as exc:
        d["error"] = str(exc)[:240]
    return d


def scan(root, jobs):
    tasks = [(root, kind, rel, row.get("crc", Path(rel).name[:8]).lower())
             for kind, row, rel in entries(root) if rel]
    results = {}
    with ProcessPoolExecutor(jobs) as pool:
        for i, record in enumerate(pool.map(inspect, tasks), 1):
            results[record["path"]] = record
            if i % 100 == 0:
                print(f"SWF {i}/{len(tasks)}", flush=True)
    return results


def basename(value):
    return value.replace("\\", "/").rsplit("/", 1)[-1].split("?")[0].casefold()


def original_configs(root):
    configs = defaultdict(list)
    for path in sorted((root / "原包配置").glob("*/*.xml")):
        kind = path.stem.split("__")[-1].lower()
        if kind == "assist":
            kind = "assistant"
        try:
            config = mod.parse(path)
        except (ET.ParseError, ValueError):
            continue
        for item in config:
            file = item.find("file")
            if file is not None and file.get("url"):
                configs[path.parent.name, kind, basename(file.get("url"))].append(item)
    return configs


class Archive:
    slot = 0

    def __init__(self, root, records):
        self.root = root
        self.xml, self.meta, self.paths = {}, {}, {}
        self.units, self.cards = defaultdict(list), {}
        self.changes, self.issues = [], []
        self.art = {}
        configs = original_configs(root)
        seen = set()
        for kind, row, rel in entries(root):
            if not rel:
                self.issues.append([row["folder"], "no-map-swf"])
                continue
            rec = records.get(rel, {})
            if not rec or "error" in rec or rec["actual"] != row.get("crc", Path(rel).name[:8]).lower():
                self.issues.append([rel, rec.get("error", "missing-or-crc-mismatch")])
                continue
            role = kind
            if kind != "map" and kind not in rec["roles"]:
                if not rec["roles"]:
                    self.issues.append([rel, "no-controller"])
                    continue
                role = rec["roles"][0]
                self.changes.append(["reclassified", rel, role])
            sha = rec["sha"]
            name = Path(rel).name.partition("__")[-1]
            key = role, name.casefold(), rec["size"]
            if key in seen or (role, sha) in seen:
                self.issues.append([rel, "duplicate"])
                continue
            seen.update((key, (role, sha)))
            identifier = role[0] + "_" + sha[:20]
            self.paths[rel] = "assets/lib/0/" + identifier + ".swf"
            self.meta[rel] = dict(rec, stamp=[rec["size"]])
            family = row.get("character") or row.get("assist") or row.get("map") or Path(name).stem
            group = row.get("franchise") or {"assistant":"援助","map":"场景","fighter":"斗士"}[role]
            matches = [unit for pack in row["packs"].split("|")
                       for unit in configs.get((pack, role, name.casefold()), ())]
            source = matches[0] if matches else None
            caption = (source.get("name") if source is not None else "") or Path(name).stem
            if caption.isdecimal() or role == "map":
                caption = family
            unit = ET.Element("map" if role == "map" else "fighter", id=identifier, name=caption)
            file = ET.SubElement(unit, "file", url=rel)
            query = ""
            if role != "map":
                unit.set("comic_type", "0")
            if source is not None:
                orig = source.find("file")
                query = orig.get("url", "").partition("?")[2]
                if role == "fighter":
                    file.set("startFrame", orig.get("startFrame", "1"))
                for child in source:
                    if child.tag in ("says", "face", "img"):
                        unit.append(deepcopy(child))
            self.cards[identifier] = dict(name=caption, family=family, group=group, tier=row.get("tier", ""),
                                          variant=Path(name).stem, sha=sha)
            self.units[role].append((len(self.units[role]), unit, rel, query, False))
            folder = Path(rel).parent
            if folder not in self.art:
                self.art[folder] = self.pictures(folder)
        # A family can have dozens of versions. Show each family once before
        # its second version and keep distinct revisions in the same order.
        for role, units in self.units.items():
            if role=="map":
                continue
            revisions = Counter()
            ranked = []
            for index, unit, path, query, inferred in units:
                family = Path(path).parent
                rank = (revisions[family], not self.art[family], index)
                revisions[family] += 1
                ranked.append((rank, unit, path, query, inferred))
            self.units[role] = ranked

    def pictures(self, folder):
        by_name = defaultdict(list)
        for p in sorted((self.root / folder).rglob("*")):
            if p.suffix.lower() not in PICTURES or not p.is_file():
                continue
            p.resolve().relative_to(self.root)
            key = p.relative_to(self.root).as_posix()
            self.paths[key] = "assets/lib/0/img/" + hashlib.sha256(key.encode()).hexdigest()[:24] + p.suffix.lower()
            by_name[p.stem.partition("__")[-1].casefold()].append(self.paths[key])
        return by_name

    def candidates(self, role):
        return self.units[role]

    def find(self, value, *, unique=True):
        return ""

    def artwork(self, unit, role, path):
        photos = self.art[Path(path).parent]
        stem = Path(path).stem.partition("__")[-1].casefold()
        tag = "img" if role == "map" else "face"
        old = unit.find(tag)
        if old is None:
            old = ET.SubElement(unit, tag)
        def photo(prefix, suffixes):
            hint = old.get(prefix+"url") or old.get(prefix+"cls") or ""
            keys = [Path(basename(hint)).stem] + [stem+s for s in suffixes]
            return next((photos[k][0] for k in keys if k and k in photos), "")
        small = photo("", ("", "_1", "1"))
        big = photo("big_", ("_b", "_2", "2"))
        bar = photo("bar_", ("_m", "_3", "3"))
        win = photo("win_", ("_w", "_4", "4"))
        old.attrib.clear()
        any_pic = next((urls[0] for urls in photos.values()), "")
        if role == "map":
            old.set("url", small or any_pic or "assets/map/random.png")
            return
        face = small or bar or big or win or any_pic or "random"
        if not small:
            self.changes.append(["portrait-fallback" if face == "random" else "family-portrait", path])
        old.attrib.update(cls=face, big_cls=big or win or face)
        if role == "fighter":
            old.attrib.update(bar_cls=bar or face, win_cls=win or big or face)
        self.cards[unit.get("id")].update(face=face, cover=big or win or face)


def embedded_picture(path):
    """Select an unmodified sprite bitmap for archives missing companion images."""
    from compiler.prepare.prepare_graphics import tags
    from compiler.assets.build_gfx_pack import parse_bitmap_tag_lenient, export_lossless
    best, score = None, 0
    for code, data in tags(path.read_bytes()):
        if code != 36 or len(data)<8:
            continue
        w, h = struct.unpack_from("<HH", data, 3)
        if not (18<=w<=380 and 30<=h<=480 and .34<=w/h<=1.2):
            continue
        bitmap = parse_bitmap_tag_lenient(code, data)
        if bitmap is None or not bitmap.rgba:
            continue
        alpha = bitmap.rgba[3::4]
        coverage = alpha.count(255) / len(alpha)
        if not (.1 < coverage < .88):
            continue
        rank = 1-abs(w/h-.72)-abs(coverage-.45)*.5
        if rank>score:
            best, score = bitmap, rank
        if score>.76:
            break
    if best is None:
        return None
    with tempfile.TemporaryDirectory() as tmp:
        export_lossless({1:best}, [1], tmp)
        return (Path(tmp)/"tex_b1.png").read_bytes()


def attachments(profile):
    """Match optional support files by SWF digest, never by a character name."""
    if not profile:
        return {}
    if not re.fullmatch("[0-9a-f]{24}", profile):
        raise ValueError("Invalid source profile")
    folder = mod.CACHE / "profiles" / profile
    data = json.loads((folder / "profile.json").read_bytes())
    result = {}
    for role in ("fighter","assistant"):
        effects = data.get("effectBy"+role.title(), {})
        for unit in mod.parse(folder / "config" / (role+".xml")):
            file, face = unit.find("file"), unit.find("face")
            if file is None:
                continue
            sha = data["movies"].get(file.get("url"))
            if not sha:
                continue
            art = face.get("cls") if face is not None else None
            link = effects.get(unit.get("id"))
            result[role,sha] = (data,art,link)
    return result


def finish_assets(docs, data, reuse):
    prior = attachments(reuse)
    base = mod.CACHE / "archive_support"
    added, support = {}, {}

    def save(raw, ext):
        sha = hashlib.sha256(raw).hexdigest()
        filename = sha+ext
        target = base / filename
        if not target.exists() or mod.digest(target)!=sha:
            mod.store(target, raw)
        url = "assets/lib/support/"+filename
        data["files"][url] = "1/"+filename
        if ext==".swf":
            data["movies"][url] = sha
        return url

    def copy(old, url, effect=False):
        if url not in old["files"]:
            return ""
        if url not in support:
            path = source_file(old,old["files"][url])
            ext = path.suffix.lower()
            if ext not in ((".swf",) if effect else PICTURES):
                return ""
            raw = path.read_bytes()
            if effect and old["movies"].get(url)!=hashlib.sha256(raw).hexdigest():
                return ""
            support[url] = save(raw,ext)
        return support[url]

    for role in ("fighter","assistant"):
        for unit in docs[role]:
            uid = unit.get("id")
            card = data["cards"].get(uid)
            if not card:
                continue
            pic = ""
            files = prior.get((role,card["sha"]))
            if files:
                old, art, effect = files
                try:
                    if effect and (link:=copy(old,effect,True)):
                        data["effectBy"+role.title()][uid] = link
                    if card["face"]=="random":
                        pic = copy(old,art)
                except (OSError, ValueError):
                    data["changes"].append(["support-unavailable",uid])
            if card["face"]!="random":
                continue
            if not pic:
                path = source_file(data, data["files"][unit.find("file").get("url")])
                try:
                    raw = embedded_picture(path)
                    if raw:
                        pic = save(raw,".png")
                except Exception as exc:
                    data["changes"].append(["no-sprite-preview",uid,str(exc)[:120]])
            if pic:
                face = unit.find("face")
                for attr in list(face.attrib):
                    if face.get(attr)=="random":
                        face.set(attr,pic)
                card.update(face=pic,cover=pic)
                added[uid]=pic
    if any(path.startswith("1/") for path in data["files"].values()):
        data["sources"].append(base.as_posix())
    data["changes"].append(["restored-portraits",len(added)])


def publish(root, records, *, activate=False, reuse=None, opening=None):
    pack = Archive(root, records)
    if not all(pack.units[k] for k in ("fighter", "assistant", "map")):
        raise ValueError("Empty archive category. Previous library kept.")
    if opening:
        # The two initial cursor positions belong to the stock selector.
        fighters = sorted(pack.units["fighter"], key=lambda item:item[0])
        positions = {item[1].get("id"):i for i,item in enumerate(fighters)}
        if len(set(opening))!=2 or any(uid not in positions for uid in opening):
            raise ValueError("Opening pair must contain two different mounted fighter IDs")
        for index, uid in zip((0,min(9,len(fighters)-1)),opening):
            origin = positions[uid]
            positions[fighters[index][1].get("id")] = origin
            fighters[origin],fighters[index] = fighters[index],fighters[origin]
        pack.units["fighter"] = [(index,*item[1:]) for index,item in enumerate(fighters)]
    docs, data = assemble([pack], mod.BUILTIN, mod.CONFIG, mod.parse)
    if opening:
        data["training"][:2] = opening
    data["archive"] = True
    data["cards"] = pack.cards
    data["issues"] = pack.issues
    finish_assets(docs, data, reuse)
    nested = {r["sha"]:root / r["path"] for r in pack.meta.values() if r["kids"]}
    if nested:
        mod_embedded.prepare(mod.CACHE, nested, mod.store)
    profile, data = mod.store_profile(docs, data)
    folder = mod.CACHE / "profiles" / profile
    mod.store(folder / "catalog.txt", (profile+"\n").encode("ascii"))
    mod.store(folder / "audit.json", json.dumps(dict(counts=data["counts"], skipped=pack.issues,
              records=list(records.values())), ensure_ascii=False, indent=1).encode())
    if activate:
        mod.store(mod.CACHE / "library.txt", (profile+"\n").encode("ascii"))
    print(profile, data["counts"], Counter(reason for _, reason in pack.issues), flush=True)
    return profile


def prepare_one(profile, sha):
    if not re.fullmatch("[0-9a-f]{24}", profile) or not re.fullmatch("[0-9a-f]{64}", sha):
        raise ValueError("Invalid profile or source digest")
    from compiler.mods import mod_graphics, mod_aot, mod_textures
    data = json.loads((mod.CACHE / "profiles" / profile / "profile.json").read_bytes())
    if not data.get("archive"):
        raise ValueError("Expected an archive profile")
    url = next((url for url, digest in data["movies"].items() if digest == sha), None)
    if url:
        path = source_file(data, data["files"][url])
    else:
        expanded, _ = mod.with_children(data)
        if "@embedded/" + sha not in expanded["movies"]:
            raise ValueError("Movie not mounted")
        path = mod_embedded.source_path(mod.CACHE, sha)
    if mod.digest(path) != sha:
        raise ValueError("Archive source changed. Reimport before continuing.")
    aot = mod.CACHE / "aot"
    gfx = mod.CACHE / "gfxpack"
    for directory in (aot, gfx):
        directory.mkdir(exist_ok=True, parents=True)
    from compiler.avm2.abc_parser import iter_swf_abc
    with ThreadPoolExecutor(max_workers=1) as pool:
        textures = pool.submit(mod_graphics._build, path, gfx, sha, compact=True)
        if iter_swf_abc(path.read_bytes()) and not mod_aot._import_one((path, aot, path.name, sha)):
            raise ValueError("AOT compilation failed")
        textures.result()
    mod_textures.prepare_atlases(mod.ROOT, {"movies":{"movie":sha}})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", nargs="?", type=Path)
    parser.add_argument("--jobs", type=int, default=3, choices=range(1, 9))
    parser.add_argument("--prepare", nargs=2, metavar=("PROFILE", "SHA"))
    parser.add_argument("--activate", action="store_true")
    parser.add_argument("--reuse", help="reuse matching effects and portraits from a local profile ID")
    parser.add_argument("--opening", nargs=2, metavar=("P1","P2"), help="starting pair from the scanned roster")
    args = parser.parse_args()
    if args.prepare:
        profile, sha = args.prepare
        if not re.fullmatch("[0-9a-f]{64}", sha):
            parser.error("Invalid source digest")
        logs = mod.CACHE / "logs"
        logs.mkdir(exist_ok=True)
        with (logs / ("mod_" + sha[:24] + ".log")).open("w", encoding="utf-8") as log:
            with redirect_stdout(log), redirect_stderr(log):
                try:
                    prepare_one(profile, sha)
                except Exception:
                    traceback.print_exc()
                    sys.exit(1)
    elif args.archive:
        folder = args.archive.resolve(strict=True)
        publish(folder, scan(folder, args.jobs), activate=args.activate, reuse=args.reuse, opening=args.opening)
    else:
        parser.error("Provide an archive folder or --prepare PROFILE SHA")
