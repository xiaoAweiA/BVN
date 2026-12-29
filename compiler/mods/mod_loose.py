"""Register individual local AS3 characters on top of the shipped tester's data."""
from __future__ import annotations
from pathlib import Path
import hashlib
import struct
import zlib
import lzma
from compiler.avm2.abc_parser import AbcError
import xml.etree.ElementTree as ET

from compiler.mods.mod_catalog import grid
from compiler.mods.mod_interfaces import document_info


def loose_files(entry: Path):
    """A file drop is scoped to that file. Do not crawl its parent directory."""
    entry = entry.resolve(strict=True)
    root = entry.parent if entry.is_file() else entry
    images = {}
    movies = []
    candidates = [entry] if entry.is_file() else sorted(
        root.rglob("*"), key=lambda p: (len(p.parts), p.as_posix().casefold()))
    if entry.is_file():
        for suffix in ("", "_1", "_2", "_3", "_4", "_b", "_m", "_w"):
            for ext in (".png", ".jpg", ".jpeg"):
                candidates.append(root/(entry.stem+suffix+ext))
    for path in candidates:
        ext = path.suffix.casefold()
        if ext not in (".swf",".png",".jpg",".jpeg") or not path.is_file():
            continue
        path.resolve().relative_to(root)
        if ext==".swf":
            movies.append(path)
        else:
            images[path.relative_to(root).as_posix().casefold()] = path
    return root, movies, images


def profile(entry, original, config, parse, *, portraits=None):
    root, sources, images = loose_files(entry)
    docs = {name:parse(original/"config"/(name+".xml")) for name in config}
    files, movies, changes, pages, exports = {}, {}, [], {}, {}
    known, defaults, added = {}, {}, {}
    for kind in ("fighter", "assistant", "map"):
        defaults[kind] = [item.get("id") for item in docs[kind] if item.find("file") is not None]
        known[kind] = {item.get("id") for item in docs[kind]}
        added[kind] = []
    def register(path):
        rel = path.relative_to(root).as_posix()
        key = "assets/loose/" + rel
        files[key] = rel
        return key

    def face(path, suffixes, fallback):
        parent = path.relative_to(root).parent
        for folder in dict.fromkeys((parent, parent.parent/"face", parent.parent/"faces",
                                     Path("face"),Path("faces"))):
            for suffix in suffixes:
                for ext in (".png",".jpg",".jpeg"):
                    key = (folder/(path.stem+suffix+ext)).as_posix().casefold()
                    if key in images:
                        return register(images[key])
        return fallback

    seen = {}
    for path in sources:
        rel = path.relative_to(root).as_posix()
        try:
            raw = path.read_bytes()
            digest = hashlib.sha256(raw).hexdigest()
            if digest in seen:
                changes.append(["duplicate",rel,seen[digest]])
                continue
            info = document_info(raw)
        except (OSError,ValueError,IndexError,OverflowError,RuntimeError,AbcError,struct.error,zlib.error,lzma.LZMAError) as exc:
            if entry.is_file():
                raise
            changes.append(["invalid-swf",rel,str(exc)[:180]])
            continue
        if not info["roles"]:
            changes.append(["no-controller",rel,info["document"]])
            continue
        seen[digest] = rel
        key = register(path)
        movies[key] = digest
        if info.get("export"):
            exports[digest] = info["export"]
        for role in info["roles"]:
            unit = path.stem.strip()
            if not unit or "," in unit or "random" in unit:
                unit = "unit_" + digest[:16]
            if unit in known[role]:
                unit += "__" + digest[:12]
            if unit in known[role]:
                raise ValueError(f"Duplicate ID for {rel}")
            known[role].add(unit)
            item = ET.SubElement(docs[role],"fighter",id=unit,name=path.stem,comic_type="0")
            swf = ET.SubElement(item,"file",url=key)
            if role=="fighter":
                swf.set("startFrame","1")
            small = face(path,("", "_1"),None)
            # Prefer the user's supplied companion. Never mix a new portrait
            # set with variants from a previous import.
            prior = None
            if not small and portraits:
                prior = portraits.lookup(role, digest, "cls")
            small = small or prior or "random"
            if prior:
                changes.append(["portrait-reused",unit,prior])
            attrs = {"cls":small}
            for attr, suffixes in (("big_cls",("_b","_2")), ("bar_cls",("_m","_3")), ("win_cls",("_w","_4"))):
                if role == "assistant" and attr != "big_cls":
                    continue
                local = face(path, suffixes, None)
                attrs[attr] = local or (portraits.lookup(role, digest, attr) if prior else None) or small
            ET.SubElement(item,"face",attrs)
            added[role].append(unit)
            changes.append(["inferred-"+role,unit,key])
            if small=="random":
                changes.append(["portrait-fallback",unit,small])
    if not movies:
        raise ValueError("No AS3 fighter or assist document found. Expected initFighter, "
                         "setFighterCtrler + setFighterMcCtrler, or setAssistCtrler.")
    for kind,group in [("fighter","char_list"),("assistant","assist_list")]:
        if added[kind]:
            order = added[kind]+defaults[kind]
            if "random" in known[kind]:
                order.append("random")
            grid(docs,group,order,pages)
    training = []
    for kind in ("fighter","assistant"):
        training += (added[kind]+defaults[kind])[:2]
    training.append(defaults["map"][0])
    data = dict(version=1,loose=True,source=root.as_posix(),files=files,movies=movies,changes=changes,
                training=training,counts={k:len(added[k])+len(defaults[k]) for k in defaults},
                imported={k:len(v) for k,v in added.items()})
    if exports:
        data["exports"] = exports
    if portraits and portraits.names:
        data["portraits"] = sorted(portraits.names)
    if pages:
        data["pages"]=pages
    return docs,data
