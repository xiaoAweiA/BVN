"""Build the self-contained BVN Windows x64 ZIP. See tools/portable/README.md."""
from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import urllib.request
from zipfile import ZipFile, ZIP_DEFLATED

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PYTHON = (
    "https://www.python.org/ftp/python/3.14.11/python-3.14.11-embed-amd64.zip",
    "52b9775fe08eb7344068fb2ea161482cd78fdccbbe921603271cd60aaaec5964",
)
LLVM = (
    "https://files.pythonhosted.org/packages/d1/af/b2e5f9ee84f05a794e62626d83a934e6fccc7a83740918a90cec85df2d6f/"
    "llvmlite-0.50.0-cp314-cp314-win_amd64.whl",
    "7ae211012c6849528a5f7cd17a78d8b2421a2813c7b4184d6c0b2ffa89a7d296",
)
NOTICES = ("LICENSE", "docs/MPL-2.0.txt", "engine/third_party/lzma/lzma.txt",
           "engine/third_party/minimp3/LICENSE", "engine/third_party/zlib/README",
           "engine/third_party/zlib/zlib.h")
UI = ("Anton-Regular.ttf", "SmileySans-Oblique.ttf", "MaShanZheng-Regular.ttf", "stroke.png",
      "dry-ink.png", "anton-OFL.txt", "mashanzheng-OFL.txt", "smiley-OFL.txt")
TOOLS = ("bvn_imgtool.exe", "bvn_pack_textures.exe", "bvn_bitmap_bake.dll")


def load(cache, spec, directory):
    url, digest = spec
    path = cache / url.rpartition("/")[2]
    if not path.exists():
        cache.mkdir(exist_ok=True, parents=True)
        with tempfile.TemporaryDirectory(dir=cache) as work:
            temp = Path(work) / path.name
            with urllib.request.urlopen(url, timeout=90) as source, temp.open("wb") as out:
                shutil.copyfileobj(source, out)
            if hashlib.sha256(temp.read_bytes()).hexdigest() != digest:
                raise ValueError("Download verification failed: " + path.name)
            temp.rename(path)
    if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
        raise ValueError("Cache verification failed: " + path.name)
    with ZipFile(path) as z:
        z.extractall(directory)


def copy(source, target):
    target.parent.mkdir(exist_ok=True, parents=True)
    shutil.copyfile(source, target)


def csharp(target, *files, icon=None):
    compiler = Path(os.environ["SystemRoot"]) / "Microsoft.NET/Framework64/v4.0.30319/csc.exe"
    args = [compiler, "/nologo", "/codepage:65001", "/optimize", "/platform:x64",
            "/reference:System.Drawing.dll", "/out:" + str(target)]
    if icon:
        args += ["/target:winexe", "/reference:System.Windows.Forms.dll",
                 "/reference:System.Web.Extensions.dll", "/win32icon:" + str(icon)]
    else:
        args.append("/target:exe")
    subprocess.run(args + [HERE / name for name in files], check=True)


def stage(folder, cache):
    folder.mkdir()
    runtime = folder / "runtime"
    py = runtime / ".venv/Scripts"
    load(cache, PYTHON, py)
    load(cache, LLVM, py)
    # ProcessPoolExecutor and the AOT compiler's isolated subprocesses all
    # resolve this same copy. No PATH, registry or system Python lookup.
    (py / "python314._pth").write_text("python314.zip\n.\n..\\..\\.\n", encoding="ascii")
    for script in (ROOT / "compiler").rglob("*.py"):
        if script.resolve() != script or any(part.startswith(".") for part in script.relative_to(ROOT).parts):
            raise ValueError(f"Unexpected compiler source: {script.name}")
        copy(script, runtime / script.relative_to(ROOT))
    for name in NOTICES:
        copy(ROOT / name, runtime / "licenses" / name)
    for name in UI:
        copy(ROOT / "engine/ui" / name, runtime / "engine/ui" / name)
    for name in TOOLS:
        copy(ROOT / "engine/build/Release" / name, runtime / "engine/build/Release" / name)
    copy(HERE / "使用说明.md", folder / "使用说明.txt")
    generator = folder.parent / "MakeIcon.exe"
    icon = folder.parent / "app.ico"
    csharp(generator, "Icons.cs", "MakeIcon.cs")
    subprocess.run([generator, icon, ROOT / "BVN.exe", runtime / "BVN.exe"], check=True)
    csharp(folder / "BVN.exe", "Icons.cs", "Import.cs", "Wizard.cs", "Actions.cs", icon=icon)
    # Confirm that the embedded interpreter and LLVM work without the SDKs.
    test = ("from compiler import portable; import llvmlite.binding as llvm;"
            "llvm.initialize_native_target(); llvm.initialize_native_asmprinter();"
            "print(llvm.get_default_triple())")
    subprocess.run([py / "python.exe", "-B", "-c", test], check=True, cwd=folder,
                   env={**os.environ, "PATH": str(Path(os.environ["SystemRoot"]) / "System32")})


def main():
    opts = argparse.ArgumentParser(description=__doc__)
    opts.add_argument("--cache", type=Path, default=ROOT / "build/portable")
    opts.add_argument("--out", type=Path, default=ROOT / "dist/BVN-Windows-x64.zip")
    opts.add_argument("--skip-native", action="store_true", help="Use existing static-CRT Release files")
    args = opts.parse_args()
    if not args.skip_native:
        subprocess.run(["cmake", "-S", "engine", "-B", "engine/build", "-A", "x64",
                        "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded"], check=True, cwd=ROOT)
        subprocess.run(["cmake", "--build", "engine/build", "--config", "Release", "--parallel", "1"],
                       check=True, cwd=ROOT, env={**os.environ, "_CL_": "/MP1"})
    output = args.out.absolute()
    output.parent.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(prefix=".portable-", dir=output.parent) as work:
        folder = Path(work) / "BVN"
        stage(folder, args.cache)
        temp = folder.parent / output.name
        with ZipFile(temp, "w", ZIP_DEFLATED, compresslevel=5) as z:
            for path in sorted(folder.rglob("*")):
                if path.is_file():
                    if path.suffix.lower() in {".swf", ".log", ".pdb", ".obj", ".mp3"}:
                        raise ValueError("Unexpected package contents: " + path.name)
                    z.write(path, path.relative_to(folder.parent))
        with ZipFile(temp, "r") as z:
            if z.testzip():
                raise ValueError("ZIP validation failed")
        temp.replace(output)
    print(output.name, hashlib.sha256(output.read_bytes()).hexdigest())


if __name__ == "__main__":
    main()