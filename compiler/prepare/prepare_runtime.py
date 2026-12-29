"""Build disposable, verified Flash body caches from the local game files."""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import struct
from compiler.assets.swf_model import decompress_swf

from compiler import ROOT
CACHE=ROOT/"data/cache/swf"

def prepare(path):
    source=path.read_bytes()
    sha=hashlib.sha256(source)
    version, body=decompress_swf(source)
    fws=b"FWS"+bytes([version])+struct.pack("<I",8+len(body))+body
    cache=b"BVS1"+sha.digest()+hashlib.sha256(fws).digest()+fws
    dest=CACHE/(sha.hexdigest()+".bvs")
    if not dest.exists() or cache!=dest.read_bytes():
        temp=dest.with_suffix(".tmp")
        temp.write_bytes(cache)
        temp.replace(dest)
    return len(source),len(cache)

def main():
    CACHE.mkdir(parents=True,exist_ok=True)
    original=ROOT/"reference/swf_output_344/extracted/swf_output"
    files=set(original.rglob("*.swf"))
    registry=json.loads((ROOT/"data/aot/embedded/registry.json").read_text(encoding="utf-8"))
    files.update((ROOT/item["swf"]).resolve() for item in registry.values())
    with ThreadPoolExecutor(4) as pool:
        sizes=list(pool.map(prepare,sorted(files)))
    print(f"Prepared {len(sizes)} SWFs, source={sum(x for x,y in sizes)} bytes, cache={sum(y for x,y in sizes)} bytes")

if __name__=="__main__":
    main()
