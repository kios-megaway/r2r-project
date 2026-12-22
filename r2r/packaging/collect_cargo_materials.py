#!/usr/bin/env python3
"""Collect the locked production/build Cargo graph, license texts and source archives.

Input metadata must be generated with --locked --filter-platform for the actual
release target. Development-only dependencies are excluded from the graph.
"""
import argparse
import hashlib
import json
import re
import shutil
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.request import urlopen


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def production_ids(metadata):
    nodes = {n['id']: n for n in metadata['resolve']['nodes']}
    seen, todo = set(), [metadata['resolve']['root']]
    while todo:
        package = todo.pop()
        if package in seen:
            continue
        seen.add(package)
        todo.extend(d['pkg'] for d in nodes[package]['deps']
                    if any(k['kind'] != 'dev' for k in d['dep_kinds']))
    return seen


def license_files(directory):
    return sorted(p for p in directory.iterdir() if p.is_file() and
                  p.name.lower().startswith(('license', 'licence', 'copying', 'notice', 'unlicense')))


def fetch_supplement(package, directory, output):
    vcs = directory / '.cargo_vcs_info.json'
    repo = (package.get('repository') or '').removesuffix('.git').rstrip('/')
    if not vcs.is_file() or not re.fullmatch(r'https://github.com/[\w.-]+/[\w.-]+', repo):
        return []
    revision = json.loads(vcs.read_text())['git']['sha1']
    if not re.fullmatch(r'[a-f0-9]{40}', revision):
        raise ValueError('invalid crate source revision')
    results = []
    for name in ('LICENSE', 'LICENSE-MIT', 'LICENSE-APACHE', 'LICENSE.md', 'LICENSE.txt', 'COPYING', 'NOTICE'):
        url = repo.replace('https://github.com/', 'https://raw.githubusercontent.com/') + '/' + revision + '/' + name
        try:
            with urlopen(url, timeout=15) as response:
                content = response.read(1024 * 1024)
            if not content or content.lstrip().startswith(b'<!DOCTYPE'):
                continue
            target = output / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(content)
            results.append({'path': str(target.name), 'source': url, 'sha256': sha256(target)})
        except HTTPError as exc:
            if exc.code not in (404, 403):
                raise
        except (URLError, TimeoutError):
            continue
    return results


def collect(metadata_path, output, cargo_home, zenoh_sources, offline=False, target_triple=None):
    metadata = json.loads(metadata_path.read_text())
    lock = (Path(__file__).resolve().parents[1] / 'deps/patches/zenoh-0.11-r2r/Cargo.lock').read_text()
    checksums = {}
    for block in lock.split('[[package]]')[1:]:
        fields = dict(re.findall(r'^([a-z]+) = "([^"]+)"', block.split('\n[')[0], re.M))
        if 'checksum' in fields:
            checksums[(fields['name'], fields['version'])] = fields['checksum']
    ids = production_ids(metadata)
    packages = sorted((p for p in metadata['packages'] if p['id'] in ids), key=lambda p: (p['name'], p['version']))
    output.mkdir(parents=True, exist_ok=True)
    records, missing = [], []
    supplements = {}
    with ThreadPoolExecutor(max_workers=6) as pool:
        futures = {}
        for p in packages:
            directory = Path(p['manifest_path']).parent
            if p['source'] and not license_files(directory) and not offline:
                dest = output / 'texts' / (p['name'] + '-' + p['version'])
                futures[p['id']] = pool.submit(fetch_supplement, p, directory, dest)
        for key, future in futures.items():
            supplements[key] = future.result()
            if supplements[key]:
                package = next(p for p in packages if p['id'] == key)
                dest = output / 'texts' / (package['name'] + '-' + package['version'])
                (dest / 'UPSTREAM.json').write_text(json.dumps(supplements[key], indent=2) + '\n')
    supplement_root = Path(__file__).resolve().parent / 'licenses/cargo'
    supplement_data = json.loads((supplement_root / 'supplements.json').read_text())
    for text in supplement_data['texts']:
        if sha256(supplement_root / text['file']) != text['sha256']:
            raise ValueError('supplement license checksum mismatch')
    declared = {(p['name'], p['version']): p for p in supplement_data['components']}
    for p in packages:
        name = p['name'] + '-' + p['version']
        directory = Path(p['manifest_path']).parent
        dest = output / 'texts' / name
        texts = license_files(directory)
        if not p['source']:
            # Workspace crates inherit the pinned upstream repository license.
            parent = directory
            while not texts and parent != parent.parent:
                parent = parent.parent
                texts = license_files(parent)
        licenses = supplements.get(p['id'], [])
        if not licenses and (dest / 'UPSTREAM.json').is_file():
            licenses = json.loads((dest / 'UPSTREAM.json').read_text())
        for source in texts:
            dest.mkdir(parents=True, exist_ok=True)
            target = dest / source.name
            shutil.copy2(source, target)
            licenses.append({'path': source.name, 'sha256': sha256(target), 'source': 'crate source archive' if p['source'] else 'pinned Zenoh source archive'})
        declaration = declared.get((p['name'], p['version']))
        if not licenses and declaration:
            selected = declaration['distributed_license']
            if selected not in (p.get('license') or '').split(' OR '):
                raise ValueError('supplement does not match published license declaration: ' + name)
            dest.mkdir(parents=True, exist_ok=True)
            source = supplement_root / (selected + '.txt')
            target = dest / source.name
            shutil.copy2(source, target)
            notice = {'name':p['name'], 'version':p['version'], 'authors':p['authors'],
                      'declared_license':p['license'], 'distributed_license':selected,
                      'basis':declaration['basis'], 'repository':p['repository']}
            (dest / 'NOTICE.json').write_text(json.dumps(notice, indent=2) + '\n')
            licenses = [{'path':f.name, 'sha256':sha256(f), 'source':'declared crate license; supplemental SPDX license-list-data v3.25.0 text and original manifest attribution'}
                        for f in (target, dest / 'NOTICE.json')]
        if not licenses:
            missing.append(name)
        record = {'name': p['name'], 'version': p['version'], 'license': p.get('license'),
                  'repository': p.get('repository'), 'source': p['source'],
                  'licenses': licenses, 'features': next(n['features'] for n in metadata['resolve']['nodes'] if n['id'] == p['id'])}
        if p['source'] and p['source'].startswith('registry+'):
            archives = list((cargo_home / 'registry/cache').glob('*/' + name + '.crate'))
            if not archives:
                raise ValueError('missing locked crate archive: ' + name)
            checksum = checksums[(p['name'], p['version'])]
            if sha256(archives[0]) != checksum:
                raise ValueError('crate checksum differs from Cargo registry checksum: ' + name)
            target = output / 'sources' / (name + '.crate')
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(archives[0], target)
            record.update(sha256=checksum, archive='sources/' + target.name,
                          download='https://static.crates.io/crates/' + p['name'] + '/' + target.name)
        else:
            record['source'] = 'Zenoh source archives and R2R patches in sources/zenoh'
        records.append(record)
    upstream = output / 'sources/zenoh'
    upstream.mkdir(parents=True, exist_ok=True)
    for name in ('c.tar.gz', 'rust.tar.gz'):
        shutil.copy2(zenoh_sources / name, upstream / name)
    patches = Path(__file__).resolve().parents[1] / 'deps/patches/zenoh-0.11-r2r'
    for p in patches.iterdir():
        if p.is_file():
            shutil.copy2(p, upstream / p.name)
    result = {'schema': 'R2R-Cargo-materials-1', 'scope': 'locked production and build dependency graph; dev-only packages excluded',
              'metadata_sha256': sha256(metadata_path), 'target': target_triple, 'components': records,
              'source_materials': [{'path': str(p.relative_to(output)), 'sha256': sha256(p)} for p in sorted(upstream.iterdir()) if p.is_file()],
              'missing_license_files': missing}
    (output / 'COMPONENTS.json').write_text(json.dumps(result, ensure_ascii=False, indent=2) + '\n')
    if missing:
        raise ValueError('missing upstream license text: ' + ', '.join(missing))
    print(f'Collected {len(records)} locked Cargo components, license texts and source archives.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--metadata', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--cargo-home', default=Path.home() / '.cargo', type=Path)
    parser.add_argument('--zenoh-sources', required=True, type=Path)
    parser.add_argument('--offline', action='store_true')
    parser.add_argument('--target', required=True, choices=['x86_64-unknown-linux-gnu', 'aarch64-unknown-linux-gnu'])
    args = parser.parse_args()
    collect(args.metadata, args.output, args.cargo_home, args.zenoh_sources, args.offline, args.target)
