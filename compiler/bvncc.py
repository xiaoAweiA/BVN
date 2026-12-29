"""解析 SWF、编译 AS3 字节码或为全新播放器构建基础资源。"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import sys

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from compiler.mods.mod_interfaces import document_info


def inspect_swf(path: Path, as_json: bool) -> int:
    blocks = []
    info = document_info(path.read_bytes(), blocks=blocks)
    if as_json:
        print(json.dumps(dict(info, blocks=blocks), ensure_ascii=False, indent=2))
        return 0
    print(f"Document: {info['document'] or '-'}   Export: {info['export'] or '-'}")
    print("BVN roles:", ", ".join(info["roles"]) or "-")
    print("DoABC:", len(blocks))
    for i, block in enumerate(blocks):
        print(f"  [{i}] {block['name']!r}  classes={block['classes']} scripts={block['scripts']} "
              f"methods={block['methods']} bodies={block['bodies']}")
    if not blocks:
        print("没有找到 AS3 字节码。纯素材 SWF 无需单独编译。")
    return 0


def compile_swf(path: Path, output: Path) -> int:
    from compiler.mods.mod_aot import prepare_aot
    if not path.is_file():
        raise ValueError(f"需要单个 SWF 文件，收到 {path}")
    modules = prepare_aot(path, output, jobs=1)
    if not modules:
        raise ValueError("没有生成 AS3 模块。请用 inspect 检查 DoABC 并查看上方编译信息。")
    name = next(iter(modules.values()))
    manifest = output / (name + ".json")
    meta = json.loads(manifest.read_bytes())
    accepted = meta.get("methods_accepted", meta["methods_compiled"])
    rejected = meta.get("methods_rejected", 0)
    print(f"AOT methods={accepted}/{meta['methods_total']} rejected={rejected}")
    print(output / meta["obj"])
    print(manifest)
    return 3 if rejected else 0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    inspect = commands.add_parser("inspect", help="查看文档类、主战或援助入口和各 ABC 块统计")
    inspect.add_argument("swf", type=Path)
    inspect.add_argument("--json", action="store_true", help="输出 JSON，包含入口类及继承的方法名")
    compile_cmd = commands.add_parser("compile", help="编译单个 SWF 的 AS3，生成 .obj 和 .json")
    compile_cmd.add_argument("swf", type=Path)
    compile_cmd.add_argument("-o", "--out", type=Path, default=Path("out/aot"), help="输出目录，默认 out/aot")
    prepare = commands.add_parser("prepare", help="从本机 FighterTester.swf 和 assets 首次生成 data")
    prepare.add_argument("--jobs", type=int, choices=range(1, 9), default=2)
    document = commands.add_parser("document", help="编译配套的 launch.swf 和 assets，保留原版应用入口")
    document.add_argument("source", type=Path, help="原版应用目录")
    document.add_argument("-o", "--out", type=Path, required=True, help="独立的应用包目录")
    document.add_argument("--jobs", type=int, choices=range(1, 9), default=2)
    run = commands.add_parser("run", help="仅运行包含 CompatTest.run 的编译器测试")
    run.add_argument("swf", type=Path)
    args = parser.parse_args(argv)
    try:
        if args.command == "inspect":
            return inspect_swf(args.swf, args.json)
        if args.command == "compile":
            return compile_swf(args.swf, args.out)
        if args.command == "document":
            from compiler.prepare.prepare_document import build_package
            meta = build_package(args.source, args.out, args.jobs)
            print(f"Verified {len(meta['files'])} files, {len(meta['movies'])} movies, "
                  f"{sum(meta['scripts'].values())} methods")
            print(f'BVN.exe --document "{args.out.resolve()}"')
            return 0
        if args.command == "prepare":
            from compiler.prepare.prepare_base import prepare as prepare_base
            prepare_base(args.jobs)
            return 0
        return subprocess.call([sys.executable, "-m", "compiler.avm2.run_compat_full",
                                args.swf.resolve()], cwd=Path(__file__).resolve().parents[1])
    except Exception as exc:
        print(f"bvncc {args.command}: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
