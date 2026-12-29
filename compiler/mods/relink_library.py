"""Move an existing merged library's roots without changing the roster.

Provide the new asset roots in the same order as the library. Only a matching
set of SWF contents can reuse this profile's compiled code and graphics.
The old profile and user settings are left intact. No source is written.
"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re

from compiler.import_mod import CACHE, CONFIG, ROOT, digest, store
from compiler.mods.mod_library import assets_root, source_file


def key(payload, files):
    return hashlib.sha256(payload + b''.join(files[k] for k in CONFIG)).hexdigest()[:24]


def load(cache, name):
    if not re.fullmatch('[0-9a-f]{24}', name):
        raise ValueError('Invalid library profile')
    folder = cache / 'profiles' / name
    if folder.resolve(strict=True) != folder.absolute():
        raise ValueError('Profile directory must be local')
    payload = (folder / 'profile.json').read_bytes()
    data = json.loads(payload)
    xml = {k: (folder / 'config' / (k + '.xml')).read_bytes() for k in CONFIG}
    if key(payload, xml) != name or not data.get('library') or data.get('version') != 1:
        raise ValueError('Library snapshot has changed')
    if (folder / 'catalog.txt').read_text('ascii').strip() != name:
        raise ValueError('Catalog snapshot is not self-contained')
    return data, xml, (folder / 'portraits.json').read_bytes()


def validate(data):
    # Check every URL before publishing. A missing sound or image must not
    # turn an otherwise valid installation into an incomplete one.
    roots = [Path(p).resolve(strict=True) for p in data['sources']]
    if not roots or len(set(roots)) != len(roots) or any(not p.is_dir() for p in roots):
        raise ValueError('Expected distinct asset directories')
    files = {}
    for url, relative in data['files'].items():
        path = source_file(data, relative)
        if not path.is_file():
            raise FileNotFoundError(path)
        files[url] = path
    hashed = {}
    for url, sha in data['movies'].items():
        if url not in files:
            raise ValueError('Missing movie ' + url)
        path = files[url]
        if path not in hashed:
            hashed[path] = digest(path)
        if hashed[path] != sha:
            raise ValueError('Changed movie, reimport required: ' + url)
    return len(files), len(hashed)


def publish_once(path, content):
    if path.exists():
        if path.read_bytes() != content:
            raise ValueError('Existing output differs: ' + str(path))
        return
    store(path, content)


def relink(roots, *, stage=False, activate=False, cache=CACHE, user=ROOT / 'data/user/mods', expected=None):
    pointer = cache / 'library.txt'
    original = pointer.read_bytes()
    name = original.decode('ascii').strip()
    if expected and expected != name:
        raise ValueError('Active library changed')
    data, xml, portraits = load(cache, name)
    if len(data['sources']) != len(roots):
        raise ValueError('Expected the same number of library roots')
    data['sources'] = [p.resolve(strict=True).as_posix() for p in roots]
    data['source'] = data['sources'][0]
    total, checked = validate(data)
    payload = json.dumps(data, ensure_ascii=False, indent=1, sort_keys=True).encode('utf8')
    target = key(payload, xml)
    summary = dict(previous=name, profile=target, files=total, movies=checked, counts=data['counts'])
    if (not stage and not activate) or target == name:
        return summary
    folder = cache / 'profiles' / target
    settings = user / target / 'settings.json'
    for path in (folder, folder / 'config', settings.parent):
        if path.resolve() != path.absolute():
            raise ValueError('Unexpected linked destination')
    for k, blob in xml.items():
        publish_once(folder / 'config' / (k + '.xml'), blob)
    publish_once(folder / 'profile.json', payload)
    publish_once(folder / 'portraits.json', portraits)
    publish_once(folder / 'catalog.txt', (target + '\n').encode('ascii'))
    previous = user / name / 'settings.json'
    if previous.is_file() and not settings.exists():
        publish_once(settings, previous.read_bytes())
    if activate:
        if pointer.read_bytes() != original:
            raise ValueError('Library changed during validation')
        store(pointer, (target + '\n').encode('ascii'))
    return summary


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('roots', type=Path, nargs='+')
    parser.add_argument('--stage', action='store_true', help='Prepare without changing library.txt')
    parser.add_argument('--activate', action='store_true', help='Publish and select the verified profile')
    parser.add_argument('--expected', help='Require this library id before relinking')
    options = parser.parse_args()
    print(json.dumps(relink([assets_root(p) for p in options.roots], stage=options.stage,
                            activate=options.activate, expected=options.expected), ensure_ascii=False))
