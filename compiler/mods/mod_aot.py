"""Compile the AS3 in a mod asset tree into an isolated, content-addressed cache."""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
from compiler import ROOT
import subprocess
import sys
import tempfile


from compiler.avm2.aot_compat import (FRAME_ERRORS, NUMERIC_CONVERSIONS, REFERENCE_CONVERSIONS, MEMBER_NAMESPACES,
                        LEXICAL_CALLS, INTEGER_PRODUCTS, PROPERTY_WRITES, numeric_compatible, reference_compatible)


_CACHE_VERSION = 4


def _needs_script_linkage(manifest: dict, obj: bytes) -> bool:
    """Legacy objects without global-slot reads or ambiguous classes are unchanged."""
    if "scriptLinkage" in manifest:
        return manifest["scriptLinkage"] != 1
    if b"bvnrt_get_global\0" in obj:
        return True
    short_names = {}
    for entry in manifest.get("classes", ()):
        name = entry["name"]
        short = name.rsplit(":", 1)[-1]
        if short_names.setdefault(short, name) != name:
            return True
    return False


def _legacy_arguments_ok(source: Path, digest: str) -> bool:
    # Legacy objects did not initialize local[param_count + 1] for
    # NEED_ARGUMENTS. A reference to "callee" alone is not a reliable test.
    from compiler.avm2.abc_parser import abc_methods, iter_swf_abc, AbcError
    raw = source.read_bytes()
    if hashlib.sha256(raw).hexdigest() != digest:
        raise ValueError(f"Movie changed during import: {source.name}")
    try:
        blocks = iter_swf_abc(raw)
        return bool(blocks) and not any(m.flags & 1 for _, abc in blocks for m in abc_methods(abc))
    except AbcError:
        return False


def _mark_compatible(path: Path, manifest: dict, original: bytes) -> None:
    # Cache the result of a one-time, content-checked compatibility scan.
    # A concurrent reimport may already have replaced the manifest.
    manifest = {"abcStringPool": 1, **manifest}
    manifest["argumentsLinkage"] = 1
    manifest["numericConversions"] = NUMERIC_CONVERSIONS
    manifest["referenceConversions"] = REFERENCE_CONVERSIONS
    manifest["memberNamespaces"] = MEMBER_NAMESPACES
    manifest["lexicalCalls"] = LEXICAL_CALLS
    manifest["integerProducts"] = INTEGER_PRODUCTS
    manifest["propertyWrites"] = PROPERTY_WRITES
    payload = json.dumps(manifest, ensure_ascii=False, indent=1, allow_nan=False).encode("utf8")
    with tempfile.TemporaryDirectory(dir=path.parent, prefix=".verified_") as tmp:
        candidate = Path(tmp) / path.name
        candidate.write_bytes(payload)
        if path.read_bytes() == original:
            os.replace(candidate, path)


def _complete(folder: Path, mid: str, digest: str, *, report: str = "",
              source: Path | None = None, mark: bool = False) -> bool:
    try:
        obj = mid + ".obj"
        path = folder / (mid + ".json")
        original = path.read_bytes()
        manifest = json.loads(original)
        if not (manifest.get("modCompiler") == _CACHE_VERSION
                and manifest["schema"] == "bvn-aot/1" and manifest["id"] == mid
                and manifest["swf_sha256"] == digest and manifest["obj"] == obj
                and manifest["prefix"] == "aot_" + mid + "_"
                and manifest["methods_total"] == manifest["methods_compiled"]
                and not manifest["methods_failed"]):
            return False
        errors = manifest.get("method_verification_errors", {})
        if not isinstance(errors, dict) or manifest.get("methods_rejected", 0) != len(errors):
            return False
        accepted = manifest.get("methods_accepted", manifest["methods_compiled"])
        if accepted < 0 or accepted + len(errors) != manifest["methods_compiled"]:
            return False
        for index, error in errors.items():
            if not (index.isdecimal() and error["offset"] >= 0):
                return False
            if error["errorID"] == 1023:
                if not error["depth"] > error["maxStack"] >= 0:
                    return False
            elif error["errorID"] == 1024:
                if not error["required"] > error["depth"] >= 0:
                    return False
            elif error["errorID"] not in FRAME_ERRORS or error.get("reason") != FRAME_ERRORS[error["errorID"]]:
                return False
        data = (folder / obj).read_bytes()
        if not (data.startswith(b"\x7fELF\x02") and hashlib.sha256(data).hexdigest() == manifest["obj_sha256"]):
            return False
        # An old object containing U+FFFD may have merged multiple public
        # or private names. Rebuild it once from its original SWF. A real
        # U+FFFD is valid and reusable in the versioned format.
        legacy_pool = "abcStringPool" not in manifest
        if not legacy_pool and manifest["abcStringPool"] != 1:
            return False
        if legacy_pool and (
                b"\xef\xbf\xbd" in original or b"\\ufffd" in original or b"\xef\xbf\xbd" in data):
            return False
        if _needs_script_linkage(manifest, data):
            return False
        legacy_args = "argumentsLinkage" not in manifest
        if not legacy_args and manifest["argumentsLinkage"] != 1:
            return False
        legacy_numeric = "numericConversions" not in manifest
        if not numeric_compatible(manifest, source, check_arguments=legacy_args):
            return False
        legacy_refs = any(k not in manifest for k in ("referenceConversions", "memberNamespaces", "lexicalCalls", "integerProducts", "propertyWrites"))
        if not reference_compatible(manifest, source):
            return False
        if source is not None and manifest["methods_total"]:
            # When both capabilities are missing the full legacy scan above
            # checked the argument flags in the same read of the movie.
            if legacy_args and not legacy_numeric and not _legacy_arguments_ok(source, digest):
                return False
            if mark and (legacy_args or legacy_numeric or legacy_refs or legacy_pool):
                _mark_compatible(path, manifest, original)
        if report and errors:
            ids = ", ".join("m" + key for key in list(errors)[:8])
            codes = ", ".join(f"#{code}" for code in sorted({e["errorID"] for e in errors.values()}))
            print(f"AOT {report} rejected {len(errors)} method(s) with VerifyError {codes} "
                  f"({ids}). Details in {mid}.json", file=sys.stderr, flush=True)
        return True
    except (OSError, ValueError, TypeError, KeyError, AttributeError):
        return False


def _compile(path: Path, folder: Path, relative: str, digest: str) -> None:
    # Import LLVM only in the worker. A failed native compiler invocation
    # must not interrupt the import or publish a partially written object.
    from compiler.avm2.aot_build import build
    mid = "mod_" + digest[:24]
    manifest = build(str(path), str(folder), id_hint=mid, source_name=relative,
                     strict=True, verbose=False, defer_verify_errors=True)
    _finish_build(folder, mid, digest, manifest)


def _finish_build(folder: Path, mid: str, digest: str, manifest: dict) -> None:
    if manifest["swf_sha256"] != digest or manifest["id"] != mid:
        raise RuntimeError("source changed while compiling")
    manifest["modCompiler"] = _CACHE_VERSION
    manifest["scriptLinkage"] = 1
    manifest["argumentsLinkage"] = 1
    (folder / (mid + ".json")).write_text(
        json.dumps(manifest, indent=1, ensure_ascii=False, allow_nan=False), encoding="utf-8")


def compile_budget(abc_bytes: int) -> int:
    # Large addFrameScript tables can dominate LLVM time even when most
    # of the SWF is small. Scale with actual bytecode, not embedded artwork.
    return max(300, min(3600, 3*((abc_bytes+1023)//1024)))


def _import_one(item) -> tuple[str, str] | None:
    path, output, relative, digest = item
    mid = "mod_" + digest[:24]
    try:
        if _complete(output, mid, digest, report=relative, source=path, mark=True):
            return digest, mid
        from compiler.avm2.abc_parser import iter_swf_abc
        blocks = iter_swf_abc(path.read_bytes())
        if not blocks:
            return None
        timeout = compile_budget(sum(len(data) for _, data in blocks))
        del blocks
        with tempfile.TemporaryDirectory(dir=output, prefix=".working_") as temp:
            pending = Path(temp)
            proc = subprocess.run(
                [sys.executable, "-B", "-X", "utf8", "-m", "compiler.mods.mod_aot",
                 "--worker", str(path.resolve()), str(pending.resolve()), relative, digest],
                cwd=ROOT,
                capture_output=True, timeout=timeout, check=False,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            if proc.returncode:
                lines = proc.stderr.decode("utf-8", errors="replace").strip().splitlines()
                message = lines[-1][:240] if lines else f"compiler exited {proc.returncode}"
                raise RuntimeError(message)
            if not _complete(pending, mid, digest, report=relative):
                raise RuntimeError("incomplete AOT output")
            for suffix in (".obj", ".json"):
                os.replace(pending / (mid + suffix), output / (mid + suffix))
        return digest, mid
    except Exception as exc:
        print(f"AOT skipped {relative}: {exc}", file=sys.stderr, flush=True)
        return None


def prepare_aot(source: Path, output: Path, jobs: int = 2, *, inventory=None) -> dict[str, str]:
    """Return SHA-256 to AOT id for unique SWFs with successfully compiled ABC."""
    source, output = Path(source).resolve(), Path(output).resolve()
    output.mkdir(parents=True, exist_ok=True)
    files = [] if inventory is not None else [source] if source.is_file() else sorted(
        (p for p in source.rglob("*") if p.is_file() and p.suffix.casefold() == ".swf"), key=lambda p: p.as_posix().casefold())
    def label(path):
        # AOT only needs a diagnostic label. A combined library can mount
        # folders on unrelated volumes without using ".." in the manifest.
        return path.relative_to(source).as_posix() if path.is_relative_to(source) else path.name
    unique = {digest:(path,output,label(path),digest)
              for digest,path in (inventory or {}).items()}
    for path in files:
        try:
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
        except OSError as exc:
            print(f"AOT skipped {path}: {exc}", file=sys.stderr, flush=True)
            continue
        relative = path.name if path == source else path.relative_to(source).as_posix()
        unique.setdefault(digest, (path, output, relative, digest))
    with ThreadPoolExecutor(max_workers=max(1, min(jobs, 2))) as pool:
        return dict(pair for pair in pool.map(_import_one, unique.values()) if pair is not None)


def main() -> None:
    if sys.argv[1:2] == ["--worker"]:
        _compile(Path(sys.argv[2]), Path(sys.argv[3]), sys.argv[4], sys.argv[5])
        return
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("--output", type=Path,
                        default=ROOT / "data/mod_cache/aot")
    parser.add_argument("--jobs", type=int, default=2)
    args = parser.parse_args()
    mapping = prepare_aot(args.source, args.output, args.jobs)
    print(f"AOT ready for {len(mapping)} unique SWFs in {args.output}")


if __name__ == "__main__":
    main()
