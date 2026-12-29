"""Precompile additional SWFs supplied to Loader.loadBytes during a roster check.

Run offline with the same mounted library as the player. This pass observes
only normal loader inputs from a single identifiable caller. The desktop
program never launches a compiler or runs objects from an unlisted package.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

from compiler.import_mod import ROOT, store
from compiler.mods import mod_embedded

INDEX = "index/loaded-v1.json"
_MAX_INPUT = 512 << 20
_HEADER = re.compile(rb"([a-f0-9]{64}) ([a-f0-9]{64}) ([1-9][0-9]{0,8})\n")


def records(stream, parents):
    """Reject any unframed output, truncated writes or non-mounted parent."""
    if stream.readline(20) != b"BVN-LOAD-1\n":
        raise ValueError("Missing loader compiler stream")
    seen, total = set(), 0
    while True:
        line = stream.readline(150)
        if line == b"end\n" and not stream.read(1):
            return
        header = _HEADER.fullmatch(line)
        if not header:
            raise ValueError("Incomplete loader compiler stream")
        parent, child = [v.decode("ascii") for v in header.groups()[:2]]
        if parent not in parents or parent == child or (parent, child) in seen:
            raise ValueError("Invalid loader dependency")
        seen.add((parent, child))
        size = int(header[3])
        total += size
        if not 8 <= size <= mod_embedded.LIMIT or total > _MAX_INPUT or len(seen) > mod_embedded.MAX_CHILDREN:
            raise ValueError("Loader input exceeds budget")
        data = stream.read(size)
        if len(data) != size or hashlib.sha256(data).hexdigest() != child:
            raise ValueError("Loader input digest mismatch")
        if data[:3] not in (b"FWS", b"CWS", b"ZWS") or not 14 <= int.from_bytes(data[4:8], "little") <= mod_embedded.LIMIT:
            raise ValueError("Invalid loader movie header")
        yield parent, child, data


def graph(cache, profile):
    if re.fullmatch("[a-f0-9]{24}", profile) is None:
        raise ValueError("Invalid profile")
    doc = json.loads((cache/"profiles"/profile/"profile.json").read_bytes())
    roots = set(doc["movies"].values())
    if not all(mod_embedded._valid_digest(key) for key in roots):
        raise ValueError("Invalid movie ID")
    embedded = mod_embedded.read_index(cache)
    loaded = mod_embedded.read_index(cache, INDEX)
    for source, targets in loaded.items():
        embedded[source] = sorted(set(embedded.get(source, [])) | set(targets))
    parents = roots | set(mod_embedded.dependencies(embedded, roots))
    return roots, parents, loaded, embedded


def build(source, folder, digest):
    from compiler.mods import mod_aot
    from compiler.mods import mod_graphics
    from compiler.avm2.abc_parser import iter_swf_abc

    key = "mod_" + digest[:24]
    aot = folder/"aot"
    gfx = folder/"gfxpack"
    aot.mkdir(exist_ok=True)
    gfx.mkdir(exist_ok=True)
    for path in (aot/(key+".json"), gfx/("gfxpack_"+key+".json")):
        if path.exists() and json.loads(path.read_bytes()).get("swf_sha256") != digest:
            raise ValueError("Conflicting cache identity")
    if iter_swf_abc(source.read_bytes()):
        if not mod_aot._complete(aot, key, digest, source=source):
            result = mod_aot._import_one((source, aot, "loadBytes/"+digest, digest))
            if result != (digest, key) or not mod_aot._complete(aot, key, digest, source=source):
                raise RuntimeError("Loader compilation failed")
    if not mod_graphics._cached(gfx, key, digest):
        mod_graphics._build(source, gfx, digest, compact=True)
        if not mod_graphics._cached(gfx, key, digest):
            raise RuntimeError("Incomplete loader graphics")


def compile_inputs(stream, cache, profile, scratch, compiler=build):
    """Publish edges only after every child passes the regular import checks."""
    roots, parents, loaded, merged = graph(cache, profile)
    tasks = {}
    pairs = []
    for parent, digest, movie in records(stream, parents):
        if digest in parents:
            raise ValueError("Loader movie is already mounted")
        if digest not in tasks:
            path = scratch/(digest+".swf")
            with path.open("xb") as output:
                output.write(movie)
            tasks[digest] = path
        pairs.append([parent, digest])
        for table in (loaded, merged):
            children = table.setdefault(parent, [])
            if digest not in children:
                children.append(digest)
                children.sort()
            if len(children) > mod_embedded.MAX_CHILDREN:
                raise ValueError("Too many children")
    if pairs:
        mod_embedded.dependencies(merged, roots)
        for digest, path in tasks.items():
            compiler(path, cache, digest)
        # Reuse the same content-addressed source cache as DefineBinaryData.
        # This lets offline verification and ABI upgrades read the original
        # ABC again without launching a panel to rediscover loadBytes.
        for digest, path in tasks.items():
            target = mod_embedded.source_path(cache, digest)
            raw = path.read_bytes()
            if hashlib.sha256(raw).hexdigest() != digest:
                raise ValueError("Loader input changed during compilation")
            if not target.is_file() or hashlib.sha256(target.read_bytes()).hexdigest() != digest:
                store(target, raw)
        store(cache/INDEX, json.dumps(loaded, sort_keys=True, separators=(",", ":")).encode("ascii"))
    return pairs


def prepare(runtime, player, profile, panel, log, timeout=240):
    """Nested movies can request their own children. Each pass uses a new VM."""
    runtime = runtime.resolve()
    cache = runtime/"data/mod_cache"
    log.mkdir(parents=True, exist_ok=True)
    env = {k:v for k,v in os.environ.items() if not k.startswith("BVN_")}
    env.update(BVN_MUTE="1", BVN_MOD_PROFILE=profile, BVN_ROSTER_CLOCKS="1",
               BVN_SETTINGS_PATH=str((log/"settings.json").resolve()))
    graph(cache, profile)
    report = dict(profile=profile, panel=panel, passes=[])
    for i in range(mod_embedded.MAX_DEPTH+1):
        with tempfile.TemporaryDirectory(prefix="loader-", dir=log) as tmp:
            with tempfile.TemporaryFile(dir=tmp) as stream, (log/f"pass-{i}.log").open("wb") as stderr:
                result = subprocess.run([player.resolve(), *panel, "--observe-loads"], cwd=runtime, env=env,
                                        timeout=timeout, stdout=stream, stderr=stderr,
                                        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
                if result.returncode not in (0, 1):
                    raise RuntimeError(f"Roster checker terminated with {result.returncode}")
                stream.seek(0)
                pairs = compile_inputs(stream, cache, profile, Path(tmp))
        report["passes"].append(dict(status=result.returncode, edges=pairs))
        store(log/"report.json", json.dumps(report, ensure_ascii=False, indent=2).encode("utf8"))
        print(f"pass {i}  status {result.returncode}  new dependencies {len(pairs)}", flush=True)
        if not pairs:
            return result.returncode
    raise ValueError("Too many nested load passes")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime-root", type=Path, default=ROOT)
    parser.add_argument("--player", type=Path, required=True, help="External loader observer supporting --observe-loads")
    parser.add_argument("--report", type=Path, required=True, help="JSON report from the external loader observer")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--case", type=int, action="append", help="Zero-based case. Defaults to failed missing-SWF loads")
    parser.add_argument("--timeout", type=int, default=240)
    args = parser.parse_args()
    data = json.loads(args.report.read_bytes())
    selected = args.case if args.case is not None else [
        int(k) for k, item in data["cases"].items() if "no AOT sidecar for SWF" in item.get("error", "")]
    failures = 0
    for i in selected:
        panel = data["cases"][str(i)]["panel"]
        if len(panel) != 5:
            parser.error("Unexpected panel")
        print("checking", i, panel[0], flush=True)
        failures += prepare(args.runtime_root, args.player, data["profile"], panel,
                            args.output/f"{i:03}", args.timeout)
    raise SystemExit(int(failures != 0))


if __name__ == "__main__":
    main()
