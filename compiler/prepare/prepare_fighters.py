"""Build the local fighter and assist SWFs. Publish only verified AOT/graphics pairs."""
from __future__ import annotations

import argparse
from concurrent.futures import ProcessPoolExecutor
import hashlib
import json
from pathlib import Path

from compiler.avm2.aot_compat import numeric_compatible
from compiler.prepare.prepare_graphics import REGISTRY, OUT, read, inspect_movie, build_gfx_pack

SOURCE = Path("reference/swf_output_344/extracted/swf_output/assets/fighter")
AOT = Path("data/aot")


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def prepare(job):
    path, name, sha, stage, force = job
    manifest = AOT / (name + ".json")
    obj = manifest.with_suffix(".obj")
    graphic = OUT / ("gfxpack_" + name + ".json")
    if stage != "graphics":
        mf = read(manifest) if manifest.exists() else {}
        if (force or mf.get("swf_sha256") != sha or mf.get("methods_failed") or
                not obj.exists() or mf.get("obj_sha256") != digest(obj) or
                not numeric_compatible(mf, path)):
            from compiler.avm2.aot_build import build
            mf = build(path.as_posix(), str(AOT), name, verbose=False)
        if mf["methods_failed"] or mf["methods_compiled"] != mf["methods_total"]:
            raise ValueError(f'{name} incomplete AOT: {mf["methods_failed"]}')
        if stage == "aot":
            return name, mf["methods_total"], None
    pack = read(graphic) if graphic.exists() else {}
    if force or pack.get("swf_sha256") != sha:
        pack = build_gfx_pack(path.as_posix(), str(OUT), name, verbose=False)
    counts = pack["stats"]["tag_counts"]
    if pack["stats"]["bitmap_total"] != sum(counts.get(str(t), 0) for t in (6, 20, 21, 35, 36, 90)):
        raise ValueError(f"{name} bitmap decode incomplete")
    inspect_movie(path, sha, {sha: pack}, not force)
    entry = dict(id=name, swf=path.as_posix(), aotDir=AOT.as_posix(), manifest=manifest.as_posix(),
                 docClass=pack.get("docSymbolClass", ""), symbols=len(pack["classMap"]),
                 stage=pack["stage"][-2:])
    return name, 0 if stage == "graphics" else mf["methods_total"], entry


def main():
    options = argparse.ArgumentParser(description=__doc__)
    options.add_argument("--jobs", type=int, default=4)
    options.add_argument("--stage", choices=("aot", "graphics", "all"), default="all",
                         help="only 'all' updates the loader registry")
    options.add_argument("--force", action="store_true")
    args = options.parse_args()
    registry = read(REGISTRY)
    existing = {v["swf"]: v["id"] for v in registry.values()}
    jobs = []
    for path in sorted(SOURCE.rglob("*.swf")):
        prefix = "fighter_" if path.parent == SOURCE else "assist_"
        name = existing.get(path.as_posix(), prefix + path.stem)
        jobs.append((path, name, digest(path), args.stage, args.force))
    if not jobs or len({name.lower() for _, name, *_ in jobs}) != len(jobs):
        raise ValueError("missing fighter files or duplicate pack names")
    methods = 0
    errors = 0
    with ProcessPoolExecutor(args.jobs) as pool:
        futures = [pool.submit(prepare, job) for job in jobs]
        for job, future in zip(jobs, futures):
            try:
                name, count, entry = future.result()
            except Exception as exc:
                errors += 1
                print(f"FAIL {job[0]}: {exc}", flush=True)
                continue
            print(f"{name} OK methods={count}", flush=True)
            methods += count
            if args.stage == "all":
                path, _, sha, *_ = job
                for stale in [k for k, v in registry.items() if v["swf"] == path.as_posix() and k != sha]:
                    del registry[stale]
                registry[sha] = entry
    if errors:
        raise SystemExit(f"{errors} failures, registry unchanged")
    if args.stage == "all":
        tmp = REGISTRY.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(registry, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
        tmp.replace(REGISTRY)
    print(f"movies={len(jobs)} methods={methods} stage={args.stage}")


if __name__ == "__main__":
    main()
