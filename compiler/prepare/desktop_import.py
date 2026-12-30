"""Discover a supported desktop entry and select its private incremental build."""
from __future__ import annotations

import ctypes
import hashlib
import os
from pathlib import Path
import re

from compiler.prepare import document_cache, prepare_document as doc
from compiler.prepare.air_runtime import validate_version, runtime_version
from compiler.prepare.document_files import linked, plain, launch_file

TARGET = re.compile(r"[^\\/:*?\"<>|]{1,32}-[0-9a-f]{12}\Z")


def worker_limit(cores, high_performance, free_mib=None, commit_mib=None):
    """Keep the compiler responsive on small machines and during multitasking."""
    cores = max(1, cores)
    count = min(8, cores - 1) if high_performance else min(4, cores // 2)
    if free_mib is not None and commit_mib is not None:
        # Physical RAM is a throughput budget. The commit limit must also
        # leave room for LLVM to link the largest movie and for the OS.
        reserve, per_job = (512, 300) if high_performance else (768, 440)
        count = min(count, (free_mib - reserve) // per_job, (commit_mib - 2560) // 640)
    return max(1, count)


def workers(high_performance=False):
    cores = getattr(os, "process_cpu_count", os.cpu_count)() or 2
    if os.name != "nt":
        return worker_limit(cores, high_performance)

    class Memory(ctypes.Structure):
        _fields_ = [("length", ctypes.c_uint32), ("load", ctypes.c_uint32),
                    ("physical", ctypes.c_uint64), ("free", ctypes.c_uint64),
                    ("commit", ctypes.c_uint64), ("available", ctypes.c_uint64),
                    ("virtual", ctypes.c_uint64 * 3)]
    state = Memory(ctypes.sizeof(Memory))
    if not ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(state)):
        return 1
    return worker_limit(cores, high_performance, state.free >> 20, state.available >> 20)


def _entry(folder):
    if (folder / "assets").is_dir():
        for name in ("launch.swf", "FighterTester.swf"):
            if (folder / name).is_file() and not linked(folder / name):
                return folder, name
    if (folder / "assets").is_dir() and launch_file(folder).is_file() and not linked(launch_file(folder)):
        return folder, launch_file(folder).name
    if (folder / "document.json").is_file() and document_cache.metadata(folder):
        if (folder / "content/launch.swf").is_file() and plain(folder / "content"):
            return folder, "document.json"
    return None


def locate(folder, runtime, *, library=False):
    """Check the selected folder first. An outer extraction folder can contain one game."""
    if not folder.is_dir() or not plain(folder):
        raise ValueError("请选择本地游戏文件夹。")
    if folder.name.casefold() == "assets" and _entry(folder.parent):
        folder = folder.parent
    direct = _entry(folder)
    if direct:
        return direct
    pending = [folder]
    found = None
    for parent in pending:
        with os.scandir(parent) as entries:
            for item in entries:
                if not item.is_dir(follow_symlinks=False):
                    continue
                path = Path(item.path)
                if (path == runtime.parent or linked(path)
                        or item.name.casefold() in {".git", ".venv", "adobe air", "meta-inf"}):
                    continue
                entry = _entry(path)
                if entry:
                    if found:
                        raise ValueError("这里有多个游戏，请直接选择要转换的游戏子目录。")
                    found = entry
                else:
                    pending.append(path)
    if not found and library:
        return folder, "library"
    if not found:
        raise ValueError("没找到游戏入口。请解压完整游戏，确认含有 launch.swf 和 assets。")
    return found


def _target(games, name, files, version):
    key = hashlib.sha256(doc.encode([files, version])).hexdigest()[:12]
    return games / (name[:32] + "-" + key)


def origin(runtime, folder):
    # Local association only. Never write the source location into a game.
    key = hashlib.sha256(os.path.normcase(str(folder)).encode("utf8")).hexdigest()
    return runtime / "imports" / (key + ".txt")


def find_target(games, association, folder, files, version, donor=None, *, library=False):
    if not plain(games) or not plain(association):
        raise ValueError("工具目录含有链接，请重新解压到本地文件夹。")
    if donor and donor.parent == games and TARGET.fullmatch(donor.name):
        return donor
    if association.is_file() and association.stat().st_size <= 256:
        try:
            name = association.read_text("utf8")
        except UnicodeError:
            name = ""
        if TARGET.fullmatch(name) and (games / name).is_dir():
            candidate = games / name
            meta = document_cache.metadata(candidate)
            if not plain(candidate) or not meta:
                raise ValueError("找不到有效的成品清单，请检查输出目录。")
            if (meta.get("schema") == "bvn-library/1") == library:
                return candidate
    stem = folder.name
    if donor and TARGET.fullmatch(donor.name):
        stem = donor.name[:-13]
    target = _target(games, stem, files, version)
    # The first converter ignored SWFs outside assets/. Derive its original
    # name as well, so adding a sibling movie does not orphan an earlier game.
    legacy = {n: sha for n, sha in files.items()
              if n == "launch.swf" or n.casefold().startswith("assets/")}
    for candidate in ([target] if library else [target, _target(games, stem, legacy, version)]):
        if candidate.exists():
            if not plain(candidate) or not document_cache.metadata(candidate):
                raise ValueError("目标文件夹已存在但不是有效成品，请先移走同名文件夹。")
            return candidate
    # An older game may have been migrated here before its first update.
    if games.is_dir() and not donor and not library:
        matches = []
        for path in games.iterdir():
            if (not TARGET.fullmatch(path.name) or path.name[:-13] != stem[:32]
                    or not path.is_dir() or linked(path)):
                continue
            meta = document_cache.metadata(path)
            previous = meta.get("files", {})
            if previous.get("launch.swf") == files["launch.swf"] and not meta.get("generation"):
                matches.append(path)
        if len(matches) == 1:
            return matches[0]
    return target


def unpack_source(folder, entry):
    if entry == "document.json":
        version = validate_version(document_cache.metadata(folder).get("airRuntime", ""))
        return folder / "content", version, folder
    return folder, runtime_version(folder), None
