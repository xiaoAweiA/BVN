"""Exercise the local Windows ZIP in an isolated directory without a compiler on PATH."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
from zipfile import ZipFile
from struct import pack

def tag(kind, data):
    if len(data) < 63:
        return pack("<H", kind << 6 | len(data)) + data
    return pack("<HI", kind << 6 | 63, len(data)) + data


def test_swf(revision=0):
    # A single script with a returnvoid method. No embedded artwork.
    abc = (pack("<HH", 16, 46) + bytes([1]*7)
           + bytes([1, 0, 0, 0, 0, 0, 0, 1, 0, 0,
                    1, 0, 1, 1, 0, 1, 3, 0xd0, 0x30, 0x47, 0, 0]))
    rect = "01111" + "".join(f"{v:015b}" for v in [0,16000,0,12000]) + "0000000"
    body = (int(rect, 2).to_bytes(9, "big") + pack("<HH", 30 << 8, 1)
            + tag(69, pack("<I", 8)) + tag(82, bytes(5) + abc)
            + tag(76, pack("<HH", 1, 0) + b"FighterTester\0")
            + tag(1, b"") + tag(0, b""))
    return b"FWS" + bytes([10 + revision]) + pack("<I", len(body)+8) + body


def test_folder(folder):
    configs = folder / "assets/config"
    configs.mkdir(parents=True)
    (folder / "FighterTester.swf").write_bytes(test_swf())
    for kind in ("fighter", "assistant", "map", "mission", "preload"):
        rows = "".join(f'<item id="{kind}{n}"><file url="{n}.swf"/></item>' for n in range(2))
        (configs / (kind + ".xml")).write_text("<root>" + rows + "</root>", "utf8")
    (configs / "select.xml").write_text("<root><char_list/><assist_list/></root>", "utf8")


def check(archive):
    with tempfile.TemporaryDirectory(dir=archive.parent, prefix=".check-") as work:
        stage = Path(work)
        with ZipFile(archive) as package:
            package.extractall(stage)
        runtime = stage / "BVN/runtime"
        for path in ("BVN.exe", "../BVN.exe", "compiler/portable.py", ".venv/Scripts/python.exe"):
            if not (runtime / path).is_file():
                raise ValueError("Missing " + path)
        env = dict(os.environ, PATH=str(Path(os.environ["SystemRoot"]) / "System32"))

        def run(mode, source, expected=0, *, high=False, counts=None):
            flags = ["--high-performance"] if high else []
            result = subprocess.run([runtime / ".venv/Scripts/python.exe", "-B", "-X", "utf8",
                                     "-m", "compiler.portable", *flags, mode, "--", source], env=env,
                                    cwd=runtime, capture_output=True, encoding="utf8", timeout=180)
            if result.returncode != expected:
                raise ValueError(result.stdout + result.stderr)
            if not expected:
                report = json.loads((runtime / "import-result.json").read_text("utf8"))
                if counts:
                    reused, newly_built = counts
                    if f"复用 {reused}    编译 {newly_built}" not in report["message"]:
                        raise ValueError(result.stdout)
                if high and "高性能编译" not in result.stdout:
                    raise ValueError("High-performance option was ignored")
                return report["target"]

        def compare(folder, package):
            originals = {p.relative_to(folder): p for p in folder.rglob("*.swf")}
            copies = {p.relative_to(package / "content"): p for p in (package / "content").rglob("*.swf")}
            if originals.keys() != copies.keys():
                raise ValueError("Lost a companion movie or kept a removed one")
            for name, original in originals.items():
                if original.samefile(copies[name]) or original.read_bytes() != copies[name].read_bytes():
                    raise ValueError("SWF was linked or changed")
            return json.loads((package / "document.json").read_bytes())

        source = stage / "中文 路径 & SWF"
        test_folder(source)
        movie = source / "FighterTester.swf"
        module = run("swf", movie)
        folder = runtime.parent / "转换结果" / module
        if len(list(folder.glob("*.obj"))) != 1 or len(list(folder.glob("*.json"))) != 1:
            raise ValueError("Missing compiled module")
        bad = source / "broken.swf"
        bad.write_bytes(b"FWS")
        run("swf", bad, 1)
        bad.unlink()
        # No loose SWF selection. Exercise the same folder action as the wizard.
        library = stage / "独立 素材"
        (library / "a").mkdir(parents=True)
        (library / "b").mkdir()
        for name, rev in [("a/外带.SWF", 1), ("b/外带.swf", 2), ("重复.swf", 1)]:
            (library / name).write_bytes(test_swf(rev))
        (library / "private.txt").write_text("do not copy")
        dest = runtime.parent / "转换结果" / run("folder", library, high=True, counts=(0, 2))
        if compare(library, dest)["schema"] != "bvn-library/1" or (dest / "content/private.txt").exists():
            raise ValueError("Invalid library")
        run("folder", library, counts=(2, 0))

        game = stage / "Desktop" / "游戏"
        (game / "assets").mkdir(parents=True)
        (game / "其他/外带").mkdir(parents=True)
        (game / "launch.swf").write_bytes(test_swf())
        (game / "assets/hero.swf").write_bytes(test_swf(1))
        extra = game / "其他/外带/hero.SWF"
        extra.write_bytes(test_swf(2))
        save = game / "bvnsave.sav"
        save.write_bytes(b'{"id":"BVN","config":{"keyInputMode":1}}')
        desktop = run("folder", game.parent, high=True, counts=(0, 3))
        output = runtime.parent / "游戏" / desktop
        compare(game, output)
        saved = output / "data/user/bvnsave.sav"
        if saved.read_bytes() != save.read_bytes() or saved.samefile(save):
            raise ValueError("Missing independent 3.3 save")
        saved.write_bytes(b"local settings")
        if run("folder", game / "assets", counts=(3, 0)) != desktop:
            raise ValueError("Reimport created a duplicate game")
        extra.write_bytes(test_swf(3))
        (game / "new.swf").write_bytes(test_swf(4))
        if run("folder", game, counts=(2, 2)) != desktop:
            raise ValueError("Updated game has a different location")
        compare(game, output)
        extra.unlink()
        run("folder", game, counts=(3, 0))
        compare(game, output)
        obj = next((output / "data/aot").glob("*.obj"))
        obj.write_bytes(b"incomplete")
        run("folder", game, counts=(2, 1))
        if obj.read_bytes() == b"incomplete" or saved.read_bytes() != b"local settings":
            raise ValueError("Repair failed or overwrote a local save")
        before = (output / "document.json").read_bytes()
        (game / "broken.swf").write_bytes(b"FWS")
        run("folder", game, 1)
        if (output / "document.json").read_bytes() != before or (output / "content/broken.swf").exists():
            raise ValueError("Failed conversion replaced a working game")

        (source / "helper.swf").write_bytes(test_swf(5))
        trial = run("folder", source)
        installed = runtime.parent / "游戏" / trial
        if (installed / "data/aot/helper.obj").stat().st_size == 0:
            raise ValueError("Missing external tester movie")
        run("tester", source, 1)
        for name in (trial, desktop):
            if not (runtime.parent / "游戏" / name / "BVN.exe").is_file():
                raise ValueError("Missing player: " + name)
        if movie.read_bytes() != test_swf():
            raise ValueError("Original SWF was changed")
        print("OK: offline folders, SWF integrity, incremental repair, rollback, saves and trial preparation")


if __name__ == "__main__":
    options = argparse.ArgumentParser(description=__doc__)
    options.add_argument("archive", type=Path)
    check(options.parse_args().archive.resolve(strict=True))
