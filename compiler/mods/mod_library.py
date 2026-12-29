"""Merge local BVN asset trees without flattening filenames or changing a source."""
from __future__ import annotations

from collections import defaultdict
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import re
import xml.etree.ElementTree as ET

from compiler.avm2.abc_parser import AbcError
import struct
import lzma
import zlib
from compiler.mods.mod_catalog import grid
from compiler.mods.mod_interfaces import document_info
from compiler.mods.mod_sounds import normalize_track, preload_audio

KINDS = ("fighter", "assistant", "map")
PANEL = {"fighter":"char_list", "assistant":"assist_list"}
MEDIA = {".swf", ".png", ".jpg", ".jpeg", ".gif", ".mp3", ".wav", ".json", ".data"}
PICTURES = (".png", ".jpg", ".jpeg")
INDEX_VERSION = 2


def assets_root(entry):
    path = Path(entry).resolve(strict=True)
    for _ in range(4):
        if (path / "config/fighter.xml").is_file():
            return path
        if not (path / "assets").is_dir():
            break
        path = (path / "assets").resolve(strict=True)
    raise ValueError("Missing config/fighter.xml in " + str(entry))


def source_file(data, relative):
    """Use the same mounted paths in packing, auditing and AIR recordings."""
    if data.get("library"):
        slot, _, relative = relative.partition("/")
        if not re.fullmatch(r"[0-9]{1,8}", slot) or int(slot) >= len(data["sources"]):
            raise ValueError("Bad library source " + slot)
        root = Path(data["sources"][int(slot)])
    else:
        root = Path(data["source"])
    if (not root.is_absolute() or ":" in relative or "\\" in relative
            or any(part in ("", ".", "..") for part in relative.split("/"))):
        raise ValueError("Bad source path " + relative)
    root = root.resolve(strict=True)
    path = (root / relative).resolve(strict=True)
    path.relative_to(root)
    return path


def relative_name(value):
    value = value.strip().replace("\\", "/")
    while value.startswith("./"):
        value = value[2:]
    if value[:7].casefold() == "assets/":
        value = value[7:]
    if ":" in value or any(x in ("", ".", "..") for x in value.split("/")):
        return ""
    return value


def movie_info(path, index):
    stat = path.stat()
    key = path.as_posix()
    stamp = [stat.st_size, stat.st_mtime_ns, stat.st_ctime_ns]
    cached = index.get(key)
    if cached and cached.get("stamp") == stamp and cached.get("version") == INDEX_VERSION:
        return cached
    raw = path.read_bytes()
    after = path.stat()
    if stamp != [after.st_size, after.st_mtime_ns, after.st_ctime_ns]:
        raise ValueError("SWF changed during import: " + key)
    meta = document_info(raw)
    item = dict(sha=hashlib.sha256(raw).hexdigest(), roles=meta["roles"], export=meta.get("export", ""),
                document=meta.get("document", ""), stamp=stamp, version=INDEX_VERSION)
    index[key] = item
    return item


def scan_index(roots, cache, parse, store):
    """Only decompress changed movies. Reuse a verified digest across mounts."""
    for slot, root in enumerate(roots):
        name = hashlib.sha256(root.as_posix().encode("utf8")).hexdigest()[:24] + ".json"
        location = cache / "index" / name
        try:
            index = json.loads(location.read_bytes())
            if not isinstance(index, dict):
                index = {}
        except (OSError, ValueError):
            index = {}
        pack = Assets(slot, root, index, parse)
        actual = {k: v for k, v in index.items() if k in pack.indexed}
        store(location, json.dumps(actual, ensure_ascii=False, sort_keys=True).encode("utf8"))
        yield pack


class Assets:
    def __init__(self, slot, root, index, parse):
        self.slot, self.root = slot, root
        self.paths, self.by_name, self.meta = {}, defaultdict(list), {}
        self.indexed, self.changes = set(), []
        self.xml = {}
        for name, choices in {"fighter":("fighter",), "assistant":("assistant", "assist"),
                              "map":("map",), "select":("select",), "preload":("preload",)}.items():
            for choice in choices:
                path = root / "config" / (choice+".xml")
                if path.is_file():
                    self.xml[name] = parse(path)
                    break
        for file in sorted(root.rglob("*"), key=lambda p:p.as_posix().casefold()):
            suffix = file.suffix.casefold()
            if suffix not in MEDIA or not file.is_file():
                continue
            file.resolve().relative_to(root)
            key = file.relative_to(root).as_posix()
            self.paths[key] = "assets/lib/" + str(slot) + "/" + key
            self.by_name[file.name.casefold()].append(key)
            embedded = False
            if suffix == ".data":
                with file.open("rb") as stream:
                    embedded = stream.read(3) in (b"FWS", b"CWS", b"ZWS")
            if (suffix == ".swf" or embedded) and (key.partition("/")[0].casefold() in
                    ("fighter","assist","assistant","map") or file.stem.casefold().startswith("effect")):
                try:
                    self.meta[key] = movie_info(file, index)
                    self.indexed.add(file.as_posix())
                except (OSError, ValueError, RuntimeError, IndexError, OverflowError, AbcError, struct.error, lzma.LZMAError, zlib.error) as exc:
                    self.changes.append(["invalid-swf",slot,key,str(exc)[:160]])
        self.folded = {k.casefold():k for k in self.paths}
        self.relative = {v:k for k,v in self.paths.items()}

    def find(self, value, *, unique=True):
        ref = relative_name(value)
        if not ref:
            return ""
        if ref in self.paths:
            return ref
        exact = self.folded.get(ref.casefold())
        if exact:
            return exact
        matches = self.by_name.get(ref.rpartition("/")[2].casefold(), ())
        return matches[0] if unique and len(matches)==1 else ""

    def artwork(self, unit, role, path):
        name = Path(path).stem
        tag = "img" if role=="map" else "face"
        face = unit.find(tag)
        if face is None:
            face = ET.SubElement(unit,tag)
        def image(prefix, *suffixes):
            key = self.find(face.get(prefix+"url","") or face.get(prefix+"cls",""))
            if key and Path(key).suffix.casefold() in PICTURES:
                return self.paths[key]
            if role=="map":
                folders = ("map/",)
            else:
                folders = ("face/", "face/"+Path(path).parent.name+"/", "face/bar/char/", "face/cover/char/")
            for suffix in suffixes:
                for ext in PICTURES:
                    for folder in folders:
                        key = self.find(folder+name+suffix+ext, unique=False)
                        if key:
                            return self.paths[key]
                    key = self.find(name+suffix+ext)
                    if key:
                        return self.paths[key]
            return ""
        if role=="map":
            pic = image("", "")
            if not pic:
                self.changes.append(["map-image-fallback",self.slot,path])
            face.set("url",pic or "assets/map/random.png")
            return
        small = image("", "", "_1")
        big = image("big_", "_b", "_2")
        bar = image("bar_", "_m", "_3") if role=="fighter" else ""
        win = image("win_", "_w", "_4") if role=="fighter" else ""
        base = small or bar or big or win or "random"
        if base=="random":
            self.changes.append(["portrait-fallback", self.slot, path])
        face.attrib.clear()
        face.attrib.update(cls=base, big_cls=big or win or base)
        if role=="fighter":
            face.attrib.update(bar_cls=bar or base, win_cls=win or big or base)

    def order(self, role):
        if role not in PANEL or "select" not in self.xml:
            return {}
        page = self.xml["select"].find(PANEL[role])
        order = {}
        if page is not None:
            for node in page.iter("item"):
                text=(node.text or "").strip()
                if text:
                    order.setdefault(text,len(order))
        return order

    def candidates(self, role):
        order = self.order(role)
        linked = set()
        for index, unit in enumerate(self.xml.get(role, ())):
            f = unit.find("file")
            uid = unit.get("id", "").strip()
            if f is None or not f.get("url"):
                continue
            source = f.get("url").strip()
            raw, _, query = source.partition("?")
            relative = self.find(raw)
            if not relative or relative not in self.meta:
                reason = "missing" if not relative else "other-format"
                self.changes.append([reason+"-"+role,self.slot,uid,source])
                continue
            meta = self.meta[relative]
            if role!="map" and role not in meta["roles"]:
                self.changes.append(["unsupported-"+role,self.slot,uid,source])
                continue
            linked.add(meta["sha"])
            rank = (0 if uid in order or not order else 1, self.slot, order.get(uid,index))
            yield rank, deepcopy(unit), relative, query, False
        for n, (path, meta) in enumerate(self.meta.items()):
            if meta["sha"] in linked:
                continue
            allowed = path.casefold().startswith("map/") if role=="map" else role in meta["roles"]
            if not allowed:
                continue
            name = Path(path).stem
            unit = ET.Element("map" if role=="map" else "fighter",id=name,name=name)
            ET.SubElement(unit,"file",url=path)
            yield (2,self.slot,n), unit, path, "", True


def _new_id(unit, meta, occupied):
    value = unit.get("id","").strip()
    if not value or "," in value or "random" in value.casefold():
        value = "unit_" + meta["sha"][:16]
    base = value
    if value in occupied:
        base = value = value+"__"+meta["sha"][:10]
    n=2
    while value in occupied:
        value=base+"_"+str(n)
        n+=1
    occupied.add(value)
    return value


def portrait_pages(docs, data):
    """Optional render hints. Keep the original Loader events and BitmapData."""
    result = {"training": {}}
    queue = []
    for role, group in PANEL.items():
        plan = data.get("pages", {}).get(group, {})
        units = {unit.get("id"): unit.find("face") for unit in docs[role]}
        selected = result["training"][group] = {}
        for key, face in units.items():
            if face is not None:
                queue.extend(face.get(attr, "") for attr in ("cls","big_cls","bar_cls","win_cls"))
                # Fast training starts can skip the selection screen. Include
                # only mounted assets. No filenames are inferred from an ID.
                urls = [face.get(attr, "") for attr in ("cls", "big_cls", "bar_cls")]
                urls = list(dict.fromkeys(url for url in urls if url and url in data["files"]))
                if key and urls:
                    selected[key] = urls
        order = plan.get("ids") or list(units)
        size = plan.get("size") or len(order) or 1
        count = (len(order) + size - 1) // size
        pages = []
        for page in range(count):
            # Use the exact same distribution as ModProfile::Pages::offset.
            first = (page * len(order) + count - 1) // count
            end = ((page + 1) * len(order) + count - 1) // count
            urls = []
            for slot, key in enumerate(order[first:end]):
                face = units.get(key)
                if face is None:
                    continue
                for attr in (("cls", "big_cls") if slot < 2 else ("cls",)):
                    url = face.get(attr, "")
                    if url in data["files"]:
                        urls.append(url)
            pages.append(list(dict.fromkeys(urls)))
        result[group] = pages
    if "map" in docs:
        queue.extend(img.get("url","") for img in docs["map"].iter("img"))
    result["images"] = list(dict.fromkeys(url for url in queue if url in data["files"]))
    return result


def assemble(packs, original, config, parse, *, ready=None):
    """Build a self-contained roster over read-only, namespaced source trees."""
    packs = list(packs)
    if not packs:
        raise ValueError("No asset roots")
    docs = {kind:parse(original/"config"/(kind+".xml")) for kind in config}
    changes, movies, files, exports, pages = [], {}, {}, {}, {}
    mounted, origins = {}, {}
    ids = {kind:[] for kind in KINDS}
    effects = {"fighter":{}, "assistant":{}}
    for pack in packs:
        for path, url in pack.paths.items():
            mounted[url] = (pack,path)

    def register(url, alias=None):
        pack, path = mounted[url]
        key = alias or url
        files[key] = str(pack.slot)+"/"+path
        if path in pack.meta:
            meta = pack.meta[path]
            movies[key] = meta["sha"]
            if meta.get("export"):
                exports[meta["sha"]] = meta["export"]
        return key

    def remember(unit):
        for node in unit.iter():
            node.tail = None
            for attr, value in node.attrib.items():
                if (attr.endswith("url") or attr.endswith("cls")) and value in mounted:
                    register(value)

    for role in KINDS:
        doc = docs[role]
        random_item = next((u for u in doc if u.get("id")=="random"),None)
        stock = list(doc)
        doc[:] = []
        occupied = {"random","random_bleach","random_naruto"}
        seen, same = {}, {}
        candidates = [(rank, pack, unit, path, query, inferred)
                      for pack in packs for rank,unit,path,query,inferred in pack.candidates(role)]
        for rank, pack, unit, path, query, inferred in sorted(candidates,key=lambda c:c[0]):
            meta = pack.meta[path]
            if ready is not None and meta["sha"] not in ready:
                continue
            file = unit.find("file")
            start = file.get("startFrame","1") if role=="fighter" else "1"
            if not start.isdecimal():
                changes.append(["invalid-start",pack.slot,path,start])
                start="1"
            # Named forms legitimately use different start frames in one SWF.
            # Preserve those control inputs even when texture/AOT data is shared.
            signature = (meta["sha"],int(start),query)
            name_size = (Path(path).name.casefold(),meta["stamp"][0],int(start),query)
            if signature in seen or name_size in same:
                kept = seen.get(signature) or same[name_size]
                changes.append(["duplicate-"+role,pack.slot,path,unit.get("id",""),kept,start])
                continue
            original_id = unit.get("id","")
            identifier = _new_id(unit,meta,occupied)
            if identifier!=original_id:
                changes.append(["renamed-"+role,pack.slot,original_id,identifier])
            unit.set("id",identifier)
            if not unit.get("name"):
                unit.set("name",Path(path).stem)
            url = register(pack.paths[path])
            file.set("url",url)
            if role=="fighter":
                file.set("startFrame",start)
            if query:
                # The local filesystem API must open the real SWF. FlashVars
                # belong to the instance's loaderInfo rather than the filename.
                file.set("parameters",query)
                changes.append(["parameters",pack.slot,identifier,query])
            if role!="map":
                effect = unit.find("effect")
                file_ref = effect.get("url","") if effect is not None else ""
                lib = pack.find(file_ref,unique=False) or pack.find("effect.swf",unique=False)
                if effect is not None:
                    unit.remove(effect)
                if lib in pack.meta and (ready is None or pack.meta[lib]["sha"] in ready):
                    effects[role][identifier] = register(pack.paths[lib])
                elif file_ref:
                    changes.append(["missing-effect",pack.slot,identifier,file_ref])
            pack.artwork(unit,role,path)
            normalize_track(unit,role,pack.paths,changes)
            remember(unit)
            if inferred:
                changes.append(["inferred-"+role,identifier,url])
            ids[role].append(identifier)
            seen[signature]=same[name_size]=identifier
            origins[role,identifier]=pack.slot
            doc.append(unit)
        if not ids[role]:
            # A characters-only package can still use the game's own arenas,
            # and a package without assists can still be tested in training.
            doc[:] = stock
            ids[role].extend(node.get("id") for node in doc if node.find("file") is not None)
            changes.append(["builtin-"+role,len(ids[role])])
        elif random_item is not None:
            doc.append(random_item)
        if role in PANEL:
            order = list(ids[role])
            if random_item is not None:
                order.append("random")
            grid(docs,PANEL[role],order,pages)
    aliases = preload_audio(docs["preload"],packs[0].xml.get("preload"),packs[0].paths,changes)
    for alias, url in aliases.items():
        register(url,alias)
    for pack in packs:
        changes.extend(pack.changes)
    # Keep the tester's original scripted arcade stages playable even if a
    # mod does not supply the same fighter IDs. Only replace missing slots.
    for i,stage in enumerate(docs["mission"].iter("stage")):
        for attr,role in (("fighter","fighter"),("assister","assistant"),("map","map")):
            if attr not in stage.attrib:
                continue
            units = stage.get(attr,"").split(",")
            options = ids[role]
            replaced = [v if v in options else options[(i*len(units)+j)%len(options)]
                        for j,v in enumerate(units)]
            if units!=replaced:
                changes.append(["mission-"+attr,i,units,replaced])
                stage.set(attr,",".join(replaced))
    def pair(kind):
        a = ids[kind][0]
        b = next((v for v in ids[kind] if origins.get((kind,v))!=origins.get((kind,a))),None)
        return [a,b or ids[kind][1%len(ids[kind])]]
    default = pair("fighter")+pair("assistant")+ids["map"][:1]
    roots = [pack.root.as_posix() for pack in packs]
    data = dict(version=1,library=True,sources=roots,source=roots[0],files=files,movies=movies,
                exports=exports,changes=changes,training=default,counts={k:len(v) for k,v in ids.items()},
                effectByFighter=effects["fighter"],effectByAssistant=effects["assistant"])
    if pages:
        data["pages"]=pages
    return docs,data
