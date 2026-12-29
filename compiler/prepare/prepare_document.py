"""Build a standalone SWF application with its own AOT and texture registry.

Standalone resources stay at their original relative paths. Saved games and
executables are never stored in the compiled document.
The player only needs the finished package, not Python or a Flex SDK.
"""
from __future__ import annotations

import argparse
from collections import deque
from concurrent.futures import FIRST_COMPLETED, ProcessPoolExecutor, wait
import os
import tempfile
import json
from pathlib import Path
import shutil

from compiler.mods import mod_embedded, mod_graphics
from compiler.avm2.abc_parser import iter_swf_abc
from compiler.prepare.air_runtime import runtime_version, validate_version
from compiler.import_mod import digest
from compiler.prepare.document_files import sources


def encode(value):
    return json.dumps(value, sort_keys=True, ensure_ascii=False, indent=1).encode("utf-8")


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


def compile_movie(args, units=None):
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
          defer_verify_errors=True, units=units)
    return sha, check_script(aot, sha)


def _part(task, first, stop, path):
    from compiler.avm2.aot_build import compile_unit
    sha, movie, _, _ = task
    return compile_unit(movie, sha, movie_id(sha), first, stop, path)


def _plan(tasks, jobs):
    """Balance large methods without changing the original ABC body order."""
    from compiler.avm2.abc_parser import parse_abc
    items = []
    for task in tasks:
        blocks = iter_swf_abc(task[1].read_bytes())
        size = sum(len(data) for _, data in blocks)
        cuts = []
        if (jobs > 1 and len(blocks) == 1 and size >= 96 * 1024
                and os.getenv("BVN_AOT_OPT", "1") != "0"):
            bodies = parse_abc(blocks[0][1]).method_bodies
            weights = [len(b.code) + 16 for b in bodies]
            weight = sum(weights)
            if weight >= 60000:
                threshold = max(26000, weight // 32)
                start = cost = 0
                for pos, value in enumerate(weights, 1):
                    cost += value
                    if cost >= threshold or pos == len(weights):
                        cuts.append((start, pos))
                        start, cost = pos, 0
        items.append((size, task[1].stat().st_size, task, cuts))
    items.sort(key=lambda x: x[:2], reverse=True)
    return items


def run_tasks(tasks, jobs, progress=None):
    """One bounded pool for both movies and method batches. Never nest workers."""
    if not tasks:
        return {}
    plan = _plan(tasks, jobs)
    if progress:
        progress(0, len(tasks), plan[0][2][1].name)
    results, fragments = {}, {}
    completed = 0
    with tempfile.TemporaryDirectory(dir=tasks[0][2].parent, prefix=".ir-") as scratch:
        queue = deque()
        for _, _, task, cuts in plan:
            if len(cuts) < 2:
                queue.append((task, None))
            else:
                fragments[task[0]] = (len(cuts), [])
                queue.extend((task, cut) for cut in cuts)
        with ProcessPoolExecutor(max_workers=max(1, min(jobs, len(queue)))) as pool:
            pending = {}
            while pending or queue:
                while queue and len(pending) < max(jobs, 1):
                    task, cut = queue.popleft()
                    if cut:
                        path = Path(scratch) / f"{task[0]}-{cut[0]}.bc"
                        future = pool.submit(_part, task, *cut, path)
                    else:
                        parts = fragments.pop(task[0], None)
                        future = pool.submit(compile_movie, task, sorted(parts[1]) if parts else None)
                    pending[future] = task, cut
                finished, _ = wait(pending, return_when=FIRST_COMPLETED)
                for future in finished:
                    task, cut = pending.pop(future)
                    name = task[1].name
                    try:
                        value = future.result()
                    except Exception as exc:
                        for item in pending:
                            item.cancel()
                        raise RuntimeError(f"转换失败，请检查 {name}。{exc}") from exc
                    if cut:
                        count, parts = fragments[task[0]]
                        parts.append(value)
                        if progress:
                            progress(completed, len(tasks), f"方法分组 {len(parts)} / {count}    {name}")
                        if len(parts) == count:
                            queue.appendleft((task, None))
                        continue
                    sha, count = value
                    if count is not None:
                        results[sha] = count
                    completed += 1
                    if progress:
                        progress(completed, len(tasks), name)
                    else:
                        print(f"[{completed}/{len(tasks)}] {movie_id(sha)} methods={count or 0}", flush=True)
    return results


def registry_for(scripts):
    return {sha: {"id": movie_id(sha), "aotDir": "data/aot", "docClass": "",
                  "manifest": f"data/aot/{movie_id(sha)}.json"}
            for sha in scripts}


def verify(package: Path, expected=None, *, library=False):
    meta = json.loads((package / "document.json").read_bytes())
    validate_version(meta.get("airRuntime", ""))
    data = package / "data"
    files = sources(package / "content", library=library)
    schema = "bvn-library/1" if library else "bvn-document/1"
    if meta["schema"] != schema or files != meta["files"] or expected is not None and expected != files:
        raise ValueError("Application data differs from source")
    if not library and (meta["document"] != "content/launch.swf" or meta["entry"] != movie_id(files["launch.swf"])):
        raise ValueError("Invalid application entry")
    scripts = meta["scripts"]
    if (not library and files["launch.swf"] not in scripts) or not set(scripts).issubset(meta["movies"]):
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


def build_package(source, output, jobs=2, graphics=None, *, runtime=None, progress=None):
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
    from compiler.prepare.document_cache import refresh
    meta, _ = refresh(source, output, files, runtime, jobs, graphics=graphics, progress=progress)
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
