"""Train and stage a Windows x64 player. The installed BVN.exe is never replaced."""
from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TRAINING = (("--stress-live", "100", "300"), ("--stress", "100", "180"), ("--training",))


def build(work: Path, phase: str, env: dict[str, str]) -> Path:
    binary = work / "bin"
    build_dir = work / "build"
    print(phase, flush=True)
    subprocess.run(["cmake", "-S", ROOT / "engine", "-B", build_dir, "-A", "x64",
                    f"-DBVN_PGO_STEP={phase}",
                    f"-DBVN_PLAYER_DIR={binary}"], check=True, env=env)
    subprocess.run(["cmake", "--build", build_dir, "--config", "Release",
                    "--target", "bvn_host", "--parallel", "2"], check=True, env=env)
    return (binary / "BVN.exe").resolve(strict=True)


def runtime_dir(work: Path) -> Path:
    for file in (work / "build/CMakeFiles").glob("*/CMakeCXXCompiler.cmake"):
        match = re.search(r'set\(CMAKE_CXX_COMPILER "([^"]+)"\)', file.read_text("utf8"))
        if match:
            directory = Path(match[1]).parent
            if any(directory.glob("pgort*.dll")):
                return directory
    raise RuntimeError("MSVC profile runtime not found beside cl.exe")


def train(exe: Path, game: Path, work: Path, env: dict[str, str]) -> None:
    # The player locates data and reference relative to its own executable.
    exe.with_suffix(".pgd").resolve(strict=True)
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = subprocess.SW_HIDE
    run = game / "run"
    run.mkdir(exist_ok=True)
    if run.resolve().parent != game:
        raise ValueError("Training needs a local run directory under the game root")
    with tempfile.TemporaryDirectory(prefix="pgo-", dir=run) as name:
        stage = Path(name)
        trainer = stage / exe.name
        shutil.copyfile(exe, trainer)
        child = dict(env, BVN_HOST_AUTO="1", BVN_MUTE="1", BVN_STRESS_LIFETIME="1",
                     BVN_STRESS_OFFSCREEN="1", BVN_STRESS_OUTPUT=str(stage),
                     BVN_SETTINGS_PATH=str(stage / "settings.json"))
        child["PATH"] = str(runtime_dir(work)) + os.pathsep + env["PATH"]
        seen = set()
        for command in TRAINING:
            print("Training", *command, flush=True)
            if command[0] == "--training":
                child["BVN_HOST_FRAMES"] = "520"
            result = subprocess.run([trainer, *command], cwd=game, env=child, startupinfo=startup,
                                    creationflags=subprocess.CREATE_NO_WINDOW, timeout=480,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            if result.returncode:
                print(result.stdout.decode("utf8", "replace")[-1800:])
                result.check_returncode()
            counters = {p for p in stage.glob("BVN!*.pgc") if p.stat().st_size}
            if not counters - seen:
                raise RuntimeError(f"No profiling counters from {command[0]}")
            seen = counters
        for counter in seen:
            shutil.copyfile(counter, exe.parent / counter.name)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--game-root", type=Path, default=ROOT)
    parser.add_argument("--work", type=Path, help="Existing parent directory for temporary build files")
    parser.add_argument("--output", type=Path, default=ROOT / "dist/BVN.exe")
    args = parser.parse_args()
    game = args.game_root.resolve(strict=True)
    target = args.output.resolve()
    if os.name != "nt" or not all((game / part).is_dir() for part in ("data", "reference")):
        parser.error("Requires Windows with a prepared local game root containing data and reference")
    if target.suffix.lower() != ".exe" or target in (ROOT / "BVN.exe", game / "BVN.exe"):
        parser.error("Choose a staging .exe outside the installed player path")
    target.parent.mkdir(parents=True, exist_ok=True)
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("BVN_")}
    env["VSLANG"] = "1033"
    with tempfile.TemporaryDirectory(prefix="bvn-build-", dir=args.work) as name:
        work = Path(name).resolve()
        instrumented = build(work, "GENPROFILE", env)
        old = hashlib.sha256(instrumented.read_bytes()).digest()
        train(instrumented, game, work, env)
        player = build(work, "USEPROFILE", env)
        data = player.read_bytes()
        if hashlib.sha256(data).digest() == old or re.search(rb"pgort\d+\.dll", data, re.I):
            raise RuntimeError("Refusing to stage an instrumented player")
        with tempfile.TemporaryDirectory(dir=target.parent) as dest:
            staged = Path(dest) / target.name
            staged.write_bytes(data)
            staged.replace(target)
        print("Staged", target, "SHA256", hashlib.sha256(data).hexdigest())


if __name__ == "__main__":
    main()
