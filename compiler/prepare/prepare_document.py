"""Build a standalone SWF application with its own AOT and texture registry.

Only launch.swf and supported files under assets/ enter the package. The
original desktop executable, saved games, and runtime are never imported.
The player only needs the finished package, not Python or a Flex SDK.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ProcessPoolExecutor
import json
import os
from pathlib import Path
import shutil
import tempfile

from compiler.mods import mod_embedded, mod_graphics
from compiler.avm2.abc_parser import iter_swf_abc
from compiler.prepare.air_runtime import runtime_version, validate_version
from compiler.import_mod import TYPES, digest, store


def encode(value):
    return json.dumps(value, sort_keys=True, ensure_ascii=False, indent=1).encode("utf-8")


def sources(root: Path):
    root = root.resolve(strict=True)
    launch, assets = root / "launch.swf", root / "assets"
    if not launch.is_file() or not assets.is_dir() or assets.resolve() != assets:
        raise ValueError("Expected launch.swf and a local assets directory")
    paths = [launch, *sorted(assets.rglob("*"))]
    result = {}
    for path in paths:
        if path.is_symlink() or path.resolve() != path:
            raise ValueError(f"Linked application input: {path.name}")
        if path.is_file() and path.suffix.lower() in TYPES:
            result[path.relative_to(root).as_posix()] = digest(path)
    return result


def movie_id(sha):
    if not mod_embedded._valid_digest(sha):
        raise ValueError("Invalid movie digest")
    return "doc_" + sha[:24]


def check_script(folder, sha):
    name = movie_id(sha)
    manifest = json.loads((folder / (name + ".json")).read_bytes())
    if not (manifest["schema"] == "bvn-aot/1" and manifest["id"] == name
            and manifest["obj"] == name + ".obj" and manifest["swf_sha256"] == sha
            and manifest["prefix"] == "aot_" + name + "_"
            and not manifest["methods_failed"]
            and manifest["methods_total"] == manifest["methods_compiled"]
            and manifest["obj_sha256"] == digest(folder / (name + ".obj"))):
        raise ValueError(f"Incomplete AOT module: {name}")
    return manifest["methods_total"]


def compile_movie(args):
    sha, path, package, graphics = args
    name = movie_id(sha)
    gfx, aot = package / "data/gfxpack", package / "data/aot"
    prefix = "gfxpack_" + name
    if graphics and (graphics / (prefix + ".zip")).is_file() and mod_graphics._cached(graphics, name, sha):
        for ext in (".json", ".zip"):
            shutil.copyfile(graphics / (prefix + ext), gfx / (prefix + ext))
    else:
        mod_graphics._build(path, gfx, sha, compact=True, document=True)
    if not mod_graphics._cached(gfx, name, sha):
        raise ValueError(f"Incomplete textures: {name}")
    if not iter_swf_abc(path.read_bytes()):
        return sha, None
    from compiler.avm2.aot_build import build
    build(str(path), str(aot), name, False, source_name=path.name, strict=True,
          defer_verify_errors=True)
    return sha, check_script(aot, sha)


def registry_for(scripts):
    return {sha: {"id": movie_id(sha), "aotDir": "data/aot", "docClass": "",
                  "manifest": f"data/aot/{movie_id(sha)}.json"}
            for sha in scripts}


def verify(package: Path, expected=None):
    meta = json.loads((package / "document.json").read_bytes())
    validate_version(meta.get("airRuntime", ""))
    data = package / "data"
    files = sources(package / "content")
    if meta["schema"] != "bvn-document/1" or files != meta["files"] or expected is not None and expected != files:
        raise ValueError("Application data differs from source")
    if meta["document"] != "content/launch.swf" or meta["entry"] != movie_id(files["launch.swf"]):
        raise ValueError("Invalid application entry")
    scripts = meta["scripts"]
    if files["launch.swf"] not in scripts or not set(scripts).issubset(meta["movies"]):
        raise ValueError("Missing document class")
    if json.loads((data / "aot/embedded/registry.json").read_bytes()) != registry_for(scripts):
        raise ValueError("Invalid loader registry")
    for sha in meta["movies"]:
        if not mod_graphics._cached(data / "gfxpack", movie_id(sha), sha):
            raise ValueError(f"Corrupt graphics for {sha}")
    for sha, count in scripts.items():
        if check_script(data / "aot", sha) != count:
            raise ValueError(f"Invalid method count in {sha}")
    return meta


def build_package(source, output, jobs=2, graphics=None, *, runtime=None):
    source, output = source.resolve(strict=True), output.resolve()
    if output == source or source in output.parents or output in source.parents:
        raise ValueError("Package and input must be in separate trees")
    files = sources(source)
    runtime = validate_version(runtime_version(source) if runtime is None else runtime)
    if output.exists():
        meta = verify(output, files)
        if runtime and meta.get("airRuntime") != runtime:
            raise ValueError("AIR version changed or missing in package. Build to a new output directory.")
        return meta
    output.parent.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".document-") as name:
        stage = Path(name)
        package = stage / "package"
        for subdir in ("content", "data/gfxpack", "data/aot"):
            (package / subdir).mkdir(parents=True)
        movies = {}
        for rel, sha in files.items():
            target = package / "content" / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source / rel, target)
            if target.suffix.lower() == ".swf":
                movies.setdefault(sha, target)
        nested = mod_embedded.prepare(stage / "children", movies, store)
        movies.update(nested)
        if len(set(map(movie_id, movies))) != len(movies):
            raise ValueError("Conflicting package IDs")
        scripts = {}
        tasks = [(sha, path, package, graphics) for sha, path in movies.items()]
        with ProcessPoolExecutor(max_workers=jobs) as pool:
            for i, (sha, count) in enumerate(pool.map(compile_movie, tasks), 1):
                if count is not None:
                    scripts[sha] = count
                print(f"[{i}/{len(movies)}] {movie_id(sha)} methods={count or 0}", flush=True)
        meta = dict(schema="bvn-document/1", document="content/launch.swf", airRuntime=runtime,
                    entry=movie_id(files["launch.swf"]), files=files, scripts=scripts,
                    movies=sorted(movies))
        store(package / "data/aot/embedded/registry.json", encode(registry_for(scripts)))
        store(package / "document.json", encode(meta))
        verify(package, files)
        if output.exists():
            raise FileExistsError(output)
        package.rename(output)
        return meta


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--jobs", type=int, default=2, choices=range(1, 9))
    parser.add_argument("--graphics-cache", type=Path, help="Optional local cache generated by this compiler")
    args = parser.parse_args()
    meta = build_package(args.source, args.output, args.jobs, args.graphics_cache)
    print(f"Verified {len(meta['files'])} files, {len(meta['movies'])} movies, "
          f"{len(meta['scripts'])} ABC packages, {sum(meta['scripts'].values())} methods")


if __name__ == "__main__":
    main()
