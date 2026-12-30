"""Local conversions for the Windows import wizard. Run with -m compiler.portable."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

from compiler import ROOT
from compiler.avm2.abc_parser import AbcError
from compiler.bvncc import compile_swf
from compiler.import_mod import BUILTIN, CONFIG, digest, parse, store
from compiler.mods.mod_interfaces import document_info
from compiler.prepare import prepare_document

OUTPUT = ROOT.parent / "游戏"
MODULES = ROOT.parent / "转换结果"
TESTER = OUTPUT / "FighterTester"
PLAYER = "BVN.exe"


def separate(source, destination):
    if source == destination or source in destination.parents or destination in source.parents:
        raise ValueError("请把工具和原游戏放在两个独立目录，再重新导入。")


def copy_game(source, destination):
    """Copy local data, refusing links into unrelated directories."""
    def check(folder, names):
        for name in names:
            path = Path(folder) / name
            if path.is_symlink() or path.resolve() != path:
                raise ValueError(f"资源目录中有链接，请使用实际文件。{name}")
        return []

    if source.is_symlink() or source.resolve() != source:
        raise ValueError("请使用游戏原目录里的 assets。")
    shutil.copytree(source, destination, ignore=check)


def desktop(folder, jobs, *, allow_library=False):
    from compiler.prepare import desktop_import as app, document_cache
    from compiler.prepare.document_files import plain, seed_save, launch_file

    def status(line):
        print(line, flush=True)

    status("正在查找游戏入口…")
    folder, entry = app.locate(folder, ROOT, library=allow_library)
    if entry == "FighterTester.swf":
        return tester(folder, jobs)
    library = entry == "library"
    source, version, donor = (folder, "", None) if library else app.unpack_source(folder, entry)
    destination = MODULES if library else OUTPUT
    separate(source, ROOT.resolve())
    if not donor or donor.parent != OUTPUT:
        separate(source, OUTPUT.resolve())
    separate(source, MODULES.resolve())
    if not plain(source):
        raise ValueError("请选择本地文件夹。")
    status("正在扫描文件并核对内容…")
    files = prepare_document.sources(
        source, lambda n, name: status(f"正在扫描    {n} 个文件    {name}"), library=library)
    association = app.origin(ROOT, folder)
    target = app.find_target(destination, association, folder, files, version, donor, library=library)
    status(f"找到 {len(files)} 个文件，正在检查内嵌 SWF 和缓存…")

    def progress(done, total, name):
        name = re.sub(r"(?<!\w)[0-9a-f]{64}\.swf$", "内嵌 SWF", name)
        print(f"[{done}/{total}] {name}", flush=True)

    report, reuse_count = document_cache.refresh(
        source, target, files, version, jobs, donor=donor, progress=progress,
        status=status, library=library)
    compiled = len(report["movies"]) - reuse_count
    inputs = [sha for rel, sha in files.items() if rel.lower().endswith(".swf")]
    if not library and launch_file(source) != source / "launch.swf":
        # The host alias and the AIR filename point to the same input.
        inputs.remove(files["launch.swf"])
    interior = len(report["movies"]) - len(set(inputs))
    duplicate = len(inputs) - len(set(inputs))
    summary = f"文件 {len(inputs)}    内嵌 {interior}"
    if duplicate:
        summary += f"    重复 {duplicate}"
    message = f"转换完成    {summary}    复用 {reuse_count}    编译 {compiled}"
    if library:
        store(association, target.name.encode("utf8"))
        return target, message
    saved = donor / "data/user/bvnsave.sav" if donor else source / "bvnsave.sav"
    seed_save(saved, target)
    if donor and donor != target:
        icon = donor / "data/user/game-icon.png"
        stored = target / "data/user/game-icon.png"
        if (not stored.exists() and plain(stored) and icon.is_file() and plain(icon)
                and icon.stat().st_size <= 4 << 20):
            stored.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(icon, stored)
    if not (target / PLAYER).exists():
        shutil.copyfile(ROOT / PLAYER, target / PLAYER)
    if not (target / "licenses").exists():
        shutil.copytree(ROOT / "licenses", target / "licenses")
    store(association, target.name.encode("utf8"))
    return target, message


def tester(source, jobs):
    separate(source, ROOT.resolve())
    separate(source, OUTPUT.resolve())
    if TESTER.exists():
        raise ValueError("已有试打版。导入新人物请选择人物文件夹。更换基础包请另外解压工具。")
    from compiler.prepare.document_files import plain, sources
    main = source / "FighterTester.swf"
    if not plain(main) or not main.is_file() or document_info(main.read_bytes())["document"] != "FighterTester":
        raise ValueError("缺少文档类为 FighterTester 的 FighterTester.swf。")
    assets = source / "assets"
    for name in CONFIG:
        config = assets / "config" / (name + ".xml")
        if not config.is_file():
            raise ValueError(f"缺少 assets/config/{name}.xml，请选择完整配套的基础包。")
        parse(config)
    print("正在复制试打版和配套资源…", flush=True)
    OUTPUT.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUTPUT, prefix=".tester-") as temp:
        stage = Path(temp) / "game"
        # The trial player can import more SWFs, so it needs its own tools.
        for name in (".venv", "compiler", "engine", "licenses"):
            shutil.copytree(ROOT / name, stage / name)
        target = stage / BUILTIN.relative_to(ROOT)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(main, target.parent / main.name)
        copy_game(assets, target)
        # Some trial packs keep shared libraries beside assets. They must
        # stay at the same relative URLs without copying other applications.
        for name in sources(source, library=True):
            rel = Path(name)
            if rel.parts[0].casefold() == "assets" or source / rel == main:
                continue
            companion = target.parent / rel
            companion.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source / rel, companion)
        py = stage / ".venv/Scripts/python.exe"
        subprocess.run([py, "-B", "-X", "utf8", "-u", "-m", "compiler.bvncc",
                        "prepare", "--jobs", str(jobs)], cwd=stage, check=True)
        shutil.copyfile(ROOT / PLAYER, stage / PLAYER)
        stage.rename(TESTER)
    return TESTER, "试打版准备好了，可以导入人物包文件夹。"


def single(source):
    if not source.is_file() or source.suffix.lower() != ".swf":
        raise ValueError("请选择一个 SWF 文件。")
    print("正在识别 SWF 的脚本和入口…", flush=True)
    blocks = []
    info = document_info(source.read_bytes(), blocks=blocks)
    if not blocks:
        raise ValueError("未检测到 AS3 代码。纯素材 SWF 请随完整游戏目录一起导入。")
    labels = {"fighter": "主战", "assistant": "援助"}
    roles = " / ".join(labels.get(k, k) for k in info["roles"]) or "脚本"
    print(f'{roles}　{info["document"]}　正在转换 AS3…', flush=True)
    key = digest(source)
    target = MODULES / (source.stem[:36] + "-" + key[:12])
    if target.is_symlink() or target.resolve() != target:
        raise ValueError("转换结果目录含有链接，请重新解压工具。")
    result = compile_swf(source, target)
    if digest(source) != key:
        raise ValueError("源文件有变动，请重新导入。")
    if result == 3:
        return target, "部分方法未通过验证，详见 JSON 中的 method_verification_errors。"
    if result:
        raise ValueError("编译失败。请查看日志。")
    return target, f"{roles} 已转换，输出文件是 .obj 和 .json。"


def mods(paths, trial, jobs):
    if not (TESTER / PLAYER).is_file():
        raise ValueError("请先导入含 FighterTester.swf 和 assets 的基础包。")
    if trial and (len(paths) != 1 or paths[0].suffix.lower() != ".swf"):
        raise ValueError("试打时请选择一个 SWF。")
    if not trial and not all(p.is_dir() for p in paths):
        raise ValueError("合并时请选择一个或多个完整的资源目录。")
    print("正在导入试打版，首次转换需要一些时间…", flush=True)
    with tempfile.TemporaryDirectory(dir=ROOT, prefix=".profile-") as temp:
        result = Path(temp) / "selected.txt"
        args = [TESTER / ".venv/Scripts/python.exe", "-B", "-X", "utf8", "-u", "-m",
                "compiler.import_mod", "--jobs", str(jobs), "--result", result]
        if trial:
            args += ["--no-activate"]
        subprocess.run(args + ["--", *paths], cwd=TESTER, check=True)
        profile = result.read_text("ascii").strip()
        if not re.fullmatch("[a-f0-9]{24}", profile):
            raise ValueError("没有得到有效的人物配置。")
    return profile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    speeds = parser.add_mutually_exclusive_group()
    speeds.add_argument("--jobs", choices=range(1, 9), type=int)
    speeds.add_argument("--high-performance", action="store_true",
                        help="允许增加并行任务，可能占用较多 CPU 和内存")
    parser.add_argument("action", choices=["folder", "desktop", "tester", "swf", "mods", "trial"])
    parser.add_argument("sources", type=Path, nargs="+")
    args = parser.parse_args()
    paths = [p.resolve(strict=True) for p in args.sources]
    if args.action != "mods" and len(paths) != 1:
        parser.error("请选择一个输入文件或文件夹。")
    if args.jobs is None:
        from compiler.prepare.desktop_import import workers
        args.jobs = workers(args.high_performance) if args.action != "swf" else 1
    if args.action != "swf":
        mode = "高性能" if args.high_performance else "均衡" if "--jobs" not in sys.argv else "指定"
        print(f"[workers] {mode}编译    最多 {args.jobs} 个并行任务", flush=True)
    profile = ""
    if args.action in {"desktop", "folder"}:
        target, message = desktop(paths[0], args.jobs, allow_library=args.action == "folder")
    elif args.action == "tester":
        target, message = tester(paths[0], args.jobs)
    elif args.action == "swf":
        target, message = single(paths[0])
    else:
        profile = mods(paths, args.action == "trial", args.jobs)
        target, message = TESTER, "人物已导入试打版。"
    result = {"target": target.name, "profile": profile, "message": message,
              "library": target.parent == MODULES, "tester": target == TESTER}
    store(ROOT / "import-result.json", json.dumps(result, ensure_ascii=False).encode("utf8"))


if __name__ == "__main__":
    try:
        main()
    except Exception as error:
        import traceback
        traceback.print_exc()
        if isinstance(error, AbcError):
            print("读取 SWF 失败，请检查文件是否完整，或重新导出 AS3 版本。")
        elif isinstance(error, OSError) and error.errno == 28:
            print("磁盘空间不足。请移到有足够空间的磁盘再转换。")
        elif isinstance(error, PermissionError):
            print("无法写入。请关闭运行中的游戏，把工具解压到可写的文件夹。")
        elif isinstance(error, subprocess.CalledProcessError):
            print("导入没有完成。请查看日志中的出错文件或缺失资源。")
        else:
            print(f"导入失败。{error}")
        sys.exit(1)
