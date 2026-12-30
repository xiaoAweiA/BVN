"""Reuse verified scripts and texture packs when refreshing a desktop game.

Only generated paths are swapped. Settings, saved games, the launcher and
other user files live outside those paths.
"""
from __future__ import annotations

from concurrent.futures import ProcessPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import shutil
import tempfile

from compiler.avm2.abc_parser import iter_swf_abc
from compiler.import_mod import digest, store
from compiler.mods import mod_bundle, mod_embedded, mod_graphics
from compiler.prepare import prepare_document as doc
from compiler.prepare.document_files import pack_images, plain, sources, launch_file

# Bump on a change to AOT semantics, the object ABI or texture decoding.
GENERATION = "doc-aot1-gfx3-v9"
# Same script ABI. Only verified object files can cross the texture format boundary.
GRAPHICS_ONLY = ("doc-aot1-gfx1-v7", "doc-aot1-gfx2-v8")
LEGACY = {"airRuntime", "document", "entry", "files", "movies", "schema", "scripts"}
LEGACY_AOT = ("numericConversions", "referenceConversions", "memberNamespaces",
              "lexicalCalls", "integerProducts", "propertyWrites", "abcStringPool")
INVALID = (KeyError, AttributeError, OSError, ValueError, TypeError, RecursionError)


def metadata(directory):
    path = directory / "document.json"
    try:
        if plain(path) and path.stat().st_size <= 128 * 1024**2:
            data = json.loads(path.read_bytes())
            if (isinstance(data, dict) and isinstance(data.get("files"), dict) and
                    ((data.get("schema") == "bvn-document/1" and data.get("document") == "content/launch.swf")
                     or (data.get("schema") == "bvn-library/1" and not data.get("document")))):
                return data
    except INVALID:
        pass
    return {}


def paths(directory, sha, scripted):
    name = doc.movie_id(sha)
    gfx = directory / "data/gfxpack" / ("gfxpack_" + name)
    files = [gfx.with_suffix(".json")]
    if gfx.with_suffix(".zip").exists():
        files.append(gfx.with_suffix(".zip"))
    if scripted:
        obj = directory / "data/aot" / name
        files += [obj.with_suffix(".json"), obj.with_suffix(".obj")]
    return files


def fingerprint(directory, sha, count, generation=GENERATION):
    # Derive names locally. No path supplied by a manifest is opened.
    files = paths(directory, sha, count is not None)
    if any(not plain(p) or not p.is_file() for p in files):
        raise ValueError("Missing local build product")
    values = [(p.name, digest(p)) for p in files]
    return hashlib.sha256(doc.encode([generation, sha, count, values])).hexdigest()


def legacy_check(directory, sha, movie, count):
    """Original standalone builds had no combined product checksum."""
    if bool(iter_swf_abc(movie.read_bytes())) != (count is not None):
        return False
    name = doc.movie_id(sha)
    gfx, aot = directory / "data/gfxpack", directory / "data/aot"
    if count is not None:
        manifest = json.loads((aot / (name + ".json")).read_bytes())
        if (not manifest.get("optimized") or not manifest.get("compactImports")
                or any(manifest.get(flag) != 1 for flag in LEGACY_AOT)
                or doc.check_script(aot, sha) != count):
            return False
    index = json.loads((gfx / ("gfxpack_" + name + ".json")).read_bytes())
    if not index.get("textures_only") or not mod_graphics._cached(gfx, name, sha):
        return False
    archive = gfx / ("gfxpack_" + name + ".zip")
    return (not mod_bundle.names(index) or mod_bundle.current(archive, index, verify=True))


def _redraw(args):
    sha, path, gfx = args
    mod_graphics._build(path, gfx, sha, compact=True, document=True)
    if not mod_graphics._cached(gfx, doc.movie_id(sha), sha):
        raise ValueError(f"Incomplete textures: {path.name}")
    return path.name


def reusable(directory, meta, movies, progress=None):
    scripts, products = {}, {}
    legacy = set(meta) == LEGACY
    if not legacy and meta.get("generation") not in (GENERATION, *GRAPHICS_ONLY):
        return scripts, products
    if not isinstance(meta.get("movies"), list) or not isinstance(meta.get("scripts"), dict):
        return scripts, products
    candidates = {s for s in meta["movies"] if isinstance(s, str)} & movies.keys()
    for i, sha in enumerate(sorted(candidates), 1):
        if progress and (i == 1 or i % 20 == 0):
            progress(f"正在核对缓存    {i} / {len(candidates)}")
        try:
            count = meta["scripts"].get(sha)
            if count is not None and (type(count) is not int or count < 0):
                continue
            key = fingerprint(directory, sha, count, meta.get("generation", GENERATION))
            if legacy:
                if not legacy_check(directory, sha, movies[sha], count):
                    continue
            elif meta["products"][sha] != key:
                continue
            if count is not None:
                scripts[sha] = count
            products[sha] = key
        except INVALID:
            continue  # One broken texture or object does not invalidate other movies.
    return scripts, products


def _copy(path, destination, shared):
    destination.parent.mkdir(parents=True, exist_ok=True)
    if shared:
        try:
            os.link(path, destination)
            return
        except OSError:
            pass
    shutil.copyfile(path, destination)


def _current(output, meta, expected, registry):
    try:
        index = output / "data/aot/embedded/registry.json"
        return (all(meta.get(k) == v for k, v in expected.items())
                and plain(index) and json.loads(index.read_bytes()) == registry
                and sources(output / "content", library=expected["schema"] == "bvn-library/1") == expected["files"])
    except INVALID:
        return False


def _publish(package, output, keep_content=False):
    if not output.exists():
        package.rename(output)
        return
    # The game may be running with delayed loads. Never refresh its inputs
    # while Windows still has its executable mapped.
    player = output / "BVN.exe"
    if player.exists() and os.name == "nt":
        with player.open("r+b"):
            pass
    (output / "data").mkdir(exist_ok=True)
    previous = package.parent / "previous"
    previous.mkdir()
    moved = []
    try:
        for sub in ("content", "data/aot", "data/gfxpack", "document.json"):
            if sub == "content" and keep_content:
                continue
            old, new = previous / sub, output / sub
            if new.exists():
                old.parent.mkdir(parents=True, exist_ok=True)
                new.rename(old)
            moved.append((new, old))
            (package / sub).rename(new)
    except BaseException:
        for new, old in reversed(moved):
            if new.exists():
                new.rename(package / new.relative_to(output))
            if old.exists():
                old.rename(new)
        raise


def refresh(source: Path, output: Path, files, runtime, jobs, *, graphics=None,
            donor=None, progress=None, status=None, library=False):
    keep_content = donor == output and source == output / "content" and not library
    if output == source or source in output.parents or (output in source.parents and not keep_content):
        raise ValueError("Package and input must be in separate trees")
    if any(not plain(output / sub) for sub in
           ("", "content", "data", "data/aot", "data/gfxpack", "document.json", "BVN.exe")):
        raise ValueError("成品目录含有链接，请使用本地文件夹。")
    donor = output if output.exists() or donor is None else donor
    old = metadata(donor)
    output.parent.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".document-") as name:
        stage = Path(name)
        entry = launch_file(source) if not library else None
        def input_path(rel):
            return entry if entry and rel == "launch.swf" else source / rel

        movies = {}
        for rel, sha in files.items():
            if rel.lower().endswith(".swf"):
                movies.setdefault(sha, input_path(rel))
        # A matching digest proves that a movie previously found to have no
        # embedded SWFs still needs no scan. Parents with children are always
        # read from the supplied bytes, including when repairing a damaged unit.
        children = stage / "children"
        previous = old.get("standalone", [])
        if (old.get("generation") in (GENERATION, *GRAPHICS_ONLY) and isinstance(previous, list)
                and all(mod_embedded._valid_digest(key) for key in previous)
                and old.get("standaloneHash") == hashlib.sha256(doc.encode(previous)).hexdigest()):
            known = {key: [] for key in previous if key in movies}
            if known:
                store(children / mod_embedded.INDEX, doc.encode(known))
        movies.update(mod_embedded.prepare(children, movies, store))
        standalone = sorted(key for key, deps in mod_embedded.read_index(children).items() if not deps)
        if len(set(map(doc.movie_id, movies))) != len(movies):
            raise ValueError("Conflicting package IDs")
        scripts, products = reusable(donor, old, movies, status)
        redraw = old.get("generation") in GRAPHICS_ONLY or set(old) == LEGACY
        reused = len(products)
        total = len(movies) - reused
        if status:
            status(f"找到 {len(movies)} 个 SWF，复用 {reused} 个，需编译 {total} 个。")
        expected = dict(schema="bvn-document/1", document="content/launch.swf", airRuntime=runtime,
                        entry="" if library else doc.movie_id(files["launch.swf"]), files=files, scripts=scripts,
                        movies=sorted(movies))
        if library:
            expected.update(schema="bvn-library/1", document="", entry="")
        meta = dict(expected, generation=GENERATION, products=products,
                    standalone=standalone, standaloneHash=hashlib.sha256(doc.encode(standalone)).hexdigest())
        if (not redraw and not total and donor == output and (library or files["launch.swf"] in scripts)
                and _current(output, old, expected, doc.registry_for(scripts))):
            if not library and not (output / "data/gfxpack/portraits.bvi").exists():
                pack_images(output, files)
            if old != meta:
                store(output / "document.json", doc.encode(meta))
            return meta, reused
        package = stage / "package"
        for subdir in ("content/assets", "data/gfxpack", "data/aot"):
            (package / subdir).mkdir(parents=True)
        if status:
            status(f"正在整理资源    复用 {reused}    编译 0 / {total}")
        for rel, sha in files.items():
            target = package / "content" / rel
            current = donor / "content" / rel
            share = (donor == output and not keep_content and old.get("files", {}).get(rel) == sha
                     and plain(current) and current.is_file() and digest(current) == sha)
            _copy(current if share else input_path(rel), target, share)
            if movies.get(sha) == input_path(rel):
                movies[sha] = target
        if not library:
            pack_images(package, files)
        for sha in products:
            for path in paths(donor, sha, sha in scripts):
                if redraw and path.parent.name == "gfxpack":
                    continue
                _copy(path, package / path.relative_to(donor), donor == output)
        if redraw and products:
            # All writes go to the staging package. Never open linked textures for writing.
            jobs_gfx = [(sha, movies[sha], package / "data/gfxpack") for sha in products]
            if status:
                status(f"正在更新图形缓存    0 / {reused}    保留已校验脚本")
            with ProcessPoolExecutor(max_workers=max(1, min(jobs, reused))) as pool:
                for i, name in enumerate(pool.map(_redraw, jobs_gfx), 1):
                    if status:
                        status(f"正在更新图形缓存    {i} / {reused}    {name}")
            for sha in products:
                if fingerprint(donor, sha, scripts.get(sha), old.get("generation", GENERATION)) != products[sha]:
                    raise ValueError("转换期间缓存有变动，请重新导入。")
                products[sha] = fingerprint(package, sha, scripts.get(sha))
        tasks = [(sha, path, package, graphics) for sha, path in movies.items() if sha not in products]
        scripts.update(doc.run_tasks(tasks, jobs, progress))
        if status:
            status(f"正在校验成品    复用 {reused}    已编译 {total}")
        for sha in movies:
            value = fingerprint(package, sha, scripts.get(sha))
            if sha in products and value != products[sha]:
                raise ValueError("转换期间缓存有变动，请重新导入。")
            products[sha] = value
        store(package / "data/aot/embedded/registry.json", doc.encode(doc.registry_for(scripts)))
        store(package / "document.json", doc.encode(meta))
        doc.verify(package, files, library=library)
        if sources(source, library=library) != files:
            raise ValueError("转换期间源文件有变动，请重新导入。")
        _publish(package, output, keep_content)
        return meta, reused
