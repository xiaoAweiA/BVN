"""Bootstrap a clean player tree from the local FighterTester document and assets."""
from concurrent.futures import ProcessPoolExecutor, as_completed
import json
import os
from pathlib import Path
import re
import tempfile

from compiler.avm2.abc_parser import iter_swf_abc
from compiler.assets.build_gfx_pack import build_gfx_pack
from compiler.import_mod import BUILTIN, CONFIG, ROOT, digest, parse, store
from compiler.mods import mod_embedded
from compiler.mods import mod_graphics
from compiler.mods.mod_interfaces import document_info


def _module_id(relative, sha):
    # Keep the stock IDs used by native probes and the effect library.
    name = relative.stem
    if relative.parent.name == "assistant":
        name = "assist_" + name
    if (not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]{0,79}", name)
            or name.lower().startswith(("mod_", "doc_", "base_"))
            or os.path.isreserved(name)):
        return "base_" + sha[:24]
    return name


def _compile(task):
    path, source, sha, name, stage = task
    gfx, aot = stage / "gfxpack", stage / "aot"
    pack = build_gfx_pack(str(path), str(gfx), name, False, source_name=source)
    if not mod_graphics._cached(gfx, name, sha):
        raise ValueError(f"Incomplete graphics for {source}")
    if not iter_swf_abc(path.read_bytes()):
        if name == "FighterTester":
            raise ValueError("FighterTester.swf has no AS3 bytecode")
        return None, 0
    from compiler.avm2.aot_build import build
    manifest = build(str(path), str(aot), name, False, source_name=source, strict=True)
    if (manifest["swf_sha256"] != sha or manifest["obj_sha256"] != digest(aot / (name + ".obj"))
            or manifest["methods_failed"] or manifest["methods_total"] != manifest["methods_compiled"]):
        raise ValueError(f"Incomplete AOT for {source}")
    entry = dict(id=name, swf=source, aotDir="data/aot", manifest=f"data/aot/{name}.json",
                 docClass=pack.get("docSymbolClass", ""), symbols=len(pack["classMap"]),
                 stage=pack["stage"][-2:])
    return entry, manifest["methods_total"]


def prepare(jobs=2):
    target = ROOT / "data"
    if target.exists() or target.is_symlink():
        raise FileExistsError("已有 data 目录，已保留原内容。首次构建请使用全新解压的源码目录。")
    main = BUILTIN.parent / "FighterTester.swf"
    if not main.is_file():
        raise FileNotFoundError(f"缺少 {main.relative_to(ROOT)}，请参阅 docs/modding.md")
    if document_info(main.read_bytes())["document"] != "FighterTester":
        raise ValueError("主文档类应为 FighterTester，请检查原始 SWF 和资源版本。")
    for key in CONFIG:
        parse(BUILTIN / "config" / (key + ".xml"))
    for tool in ("bvn_imgtool.exe", "bvn_bitmap_bake.dll", "bvn_pack_textures.exe"):
        if not (ROOT / "engine/build/Release" / tool).is_file():
            raise FileNotFoundError(f"缺少 {tool}，请先构建 engine/build 的 Release 版本。")
    files = [main, *sorted(BUILTIN.rglob("*.swf"))]
    # Resolve the stock IDs first so a sibling library with a matching
    # filename cannot claim the stock role.
    files.extend(sorted(p for p in BUILTIN.parent.rglob("*.swf")
                        if p != main and not p.is_relative_to(BUILTIN)))
    movies = {}
    for path in files:
        movies.setdefault(digest(path), path)
    with tempfile.TemporaryDirectory(dir=ROOT, prefix=".prepare-") as work:
        stage = Path(work) / "data"
        for folder in ("gfxpack", "aot/embedded"):
            (stage / folder).mkdir(parents=True)
        for sha, path in mod_embedded.prepare(stage / "cache", movies, store).items():
            movies.setdefault(sha, path)
        tasks = []
        names = set()
        for sha, path in movies.items():
            if path.is_relative_to(stage):
                relative = Path("data") / path.relative_to(stage)
                name = "base_" + sha[:24]
            else:
                relative = path.relative_to(ROOT)
                name = _module_id(relative, sha)
            if name.lower() in names:
                name = "base_" + sha[:24]
            if name.lower() in names:
                raise ValueError(f"Conflicting module IDs for {relative}")
            names.add(name.lower())
            tasks.append((path, relative.as_posix(), sha, name, stage))
        registry = {}
        total = 0
        print(f"Preparing {len(tasks)} movies with {jobs} worker(s)...", flush=True)
        with ProcessPoolExecutor(max_workers=jobs) as pool:
            futures = {pool.submit(_compile, task): task for task in tasks}
            for i, future in enumerate(as_completed(futures), 1):
                path, source, sha, name, _ = futures[future]
                try:
                    entry, count = future.result()
                except Exception as exc:
                    for pending in futures:
                        pending.cancel()
                    raise RuntimeError(f"{source}: {exc}") from exc
                if entry and path != main:
                    registry[sha] = entry
                total += count
                print(f"[{i}/{len(tasks)}] {name} methods={count}", flush=True)
        if any(digest(path) != sha for sha, path in movies.items()):
            raise ValueError("编译期间基础资源有变动，请重新执行 prepare。")
        store(stage / "aot/embedded/registry.json",
              json.dumps(registry, ensure_ascii=False, indent=1, sort_keys=True).encode("utf-8"))
        stage.rename(target)
    print(f"Prepared {len(tasks)} movies, {len(registry)+1} AS3 modules, {total} methods.")
