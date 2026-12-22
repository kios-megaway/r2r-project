#!/usr/bin/env python3
"""Inventory the actual staged native/Python payload and verify Cargo materials."""
import argparse
import email
import hashlib
import json
import re
import subprocess
import zipfile
from datetime import datetime, timezone
from pathlib import Path
from urllib.parse import quote


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def inventory(stage):
    fields = dict(line.split('=', 1) for line in (stage / 'VERSION').read_text().splitlines() if '=' in line)
    cargo = stage / 'licenses/cargo'
    materials = json.loads((cargo / 'COMPONENTS.json').read_text())
    if materials.get('target') != fields['arch'] + '-unknown-linux-gnu':
        raise ValueError('Cargo dependency metadata target differs from release architecture')
    if materials['missing_license_files']:
        raise ValueError('Cargo license texts are incomplete')
    for source in materials['source_materials']:
        p = cargo / source['path']
        if not p.is_file() or digest(p) != source['sha256']:
            raise ValueError('missing or modified Zenoh source material: ' + str(p))
    components = []
    root_ref = 'pkg:generic/r2r-runtime@' + fields['r2r_version'] + '?arch=' + fields['arch']
    def add(name, version, ecosystem='generic', **extra):
        ref = 'pkg:' + ecosystem + '/' + quote(name, safe='') + '@' + quote(version, safe='')
        component = dict(type='library', name=name, version=version, **{'bom-ref': ref, 'purl': ref})
        component.update(extra)
        components.append(component)
        return ref
    cargo_refs = []
    for c in materials['components']:
        for license in c['licenses']:
            p = cargo / 'texts' / (c['name'] + '-' + c['version']) / license['path']
            if not p.is_file() or digest(p) != license['sha256']:
                raise ValueError('missing or modified Cargo license text: ' + str(p))
        extra = {}
        if c.get('archive'):
            p = cargo / c['archive']
            if digest(p) != c['sha256']:
                raise ValueError('Cargo source checksum mismatch: ' + str(p))
            extra['hashes'] = [{'alg': 'SHA-256', 'content': c['sha256']}]
        if c.get('license'):
            extra['licenses'] = [{'expression': c['license'].replace('/', ' OR ')}]
        cargo_refs.append(add(c['name'], c['version'], 'cargo', **extra))
    system_records = []
    package_map = {}
    for line in (stage / 'licenses/system-packages.txt').read_text().splitlines():
        library, package = line.split('\t')
        values = subprocess.check_output(['dpkg-query', '-W', '-f=${Version}\t${source:Package}\t${source:Version}', package], text=True).split('\t')
        version, source_name, source_version = values
        copyright_path = stage / 'licenses' / (package.replace(':', '_') + '-copyright')
        if not copyright_path.is_file():
            raise ValueError('missing system package copyright: ' + package)
        ref = add(package, version, 'deb', properties=[{'name':'r2r:source-package','value':source_name}, {'name':'r2r:source-version','value':source_version}])
        package_map[library] = ref
        system_records.append(dict(library=library, package=package, version=version, source_package=source_name,
                                   source_version=source_version, copyright=str(copyright_path.relative_to(stage))))
    # Some supported CPython builds require OpenSSL 1.1 even when the host
    # distribution only provides OpenSSL 3. Record those bundled DSOs against
    # the upstream notice shipped with the runtime.
    bundled_openssl = stage / 'lib/libcrypto.so.1.1'
    if bundled_openssl.is_file():
        match = re.search(rb'OpenSSL ([0-9][A-Za-z0-9.-]+)', bundled_openssl.read_bytes())
        if not match:
            raise ValueError('cannot determine bundled OpenSSL 1.1 version')
        version = match.group(1).decode('ascii')
        copyright_path = stage / 'licenses/openssl-1.1-copyright'
        if not copyright_path.is_file():
            raise ValueError('missing bundled OpenSSL 1.1 copyright notice')
        ref = add('OpenSSL', version, licenses=[
            {'license': {'name': 'OpenSSL License'}},
            {'license': {'name': 'Original SSLeay License'}},
        ])
        for library in ('libcrypto.so.1.1', 'libssl.so.1.1'):
            if (stage / 'lib' / library).is_file():
                package_map[library] = ref
                system_records.append(dict(
                    library=library, package='bundled OpenSSL', version=version,
                    source_package='OpenSSL', source_version=version,
                    copyright=str(copyright_path.relative_to(stage))))
    python_refs = {}
    for version in fields['python_versions'].split():
        ver = version.partition(':')[0]
        if ':link' not in version:
            license = stage / 'licenses' / ('Python-' + ver + '-LICENSE.txt')
            if not license.is_file():
                raise ValueError('missing Python license: ' + ver)
        # Query the staged interpreter for its complete patch-level version.
        executable = stage / 'python' / ver / 'bin' / ('python' + ver)
        if executable.is_file():
            import os
            environment = dict(os.environ, LD_LIBRARY_PATH=str(stage/'lib'), PYTHONHOME=str(stage/'python'/ver))
            patch = subprocess.check_output([str(executable), '-I', '-c', 'import platform; print(platform.python_version())'], env=environment, text=True).strip()
        else:
            patch = ver
        python_refs[ver] = add('CPython', patch, licenses=[{'license':{'id':'Python-2.0'}}])
    wheel_seen = set()
    for wheel in sorted((stage / 'wheels').rglob('*.whl')):
        with zipfile.ZipFile(wheel) as z:
            names = z.namelist()
            metadata = email.message_from_bytes(z.read(next(n for n in names if n.endswith('.dist-info/METADATA'))))
            name, version = metadata['Name'], metadata['Version']
            if not any('license' in n.lower() or n.endswith('/COPYING') for n in names):
                raise ValueError('wheel lacks license material: ' + wheel.name)
            if (name, version) not in wheel_seen:
                wheel_seen.add((name,version))
                add(name, version, 'pypi', hashes=[{'alg':'SHA-256','content':digest(wheel)}])
    files, unresolved = [], []
    for directory in ('bin', 'lib', 'bridge'):
        for path in sorted((stage / directory).glob('*')):
            if not path.is_file() or path.read_bytes()[:4] != b'\x7fELF':
                continue
            name = path.name
            owner = root_ref
            if name.startswith('libzenohc'):
                owner = next(ref for ref in cargo_refs if '/zenoh-c@' in ref)
            elif name.startswith('libpython'):
                owner = next((ref for ver, ref in python_refs.items() if name.startswith('libpython'+ver+'.')), '')
            elif name in package_map:
                owner = package_map[name]
            elif not (name.startswith(('r2r', 'libr2r'))):
                unresolved.append(str(path.relative_to(stage)))
            files.append(dict(path=str(path.relative_to(stage)), sha256=digest(path), component=owner))
    if unresolved:
        raise ValueError('unmapped bundled native libraries: ' + ', '.join(unresolved))
    # De-duplicate components reused by multiple SONAME aliases.
    components = list({c['bom-ref']: c for c in components}.values())
    bom = {'bomFormat':'CycloneDX', 'specVersion':'1.6', 'version':1,
           'metadata':{'timestamp':datetime.now(timezone.utc).isoformat().replace('+00:00','Z'),
             'component':{'type':'application','name':'R2R Runtime','version':fields['r2r_version'],'bom-ref':root_ref,
                          'properties':[{'name':'r2r:'+k,'value':v} for k,v in fields.items()]}},
           'components':components, 'dependencies':[{'ref':root_ref,'dependsOn':sorted(c['bom-ref'] for c in components)}]}
    (stage / 'licenses/SBOM.cdx.json').write_text(json.dumps(bom,ensure_ascii=False,indent=2)+'\n')
    (stage / 'licenses/INVENTORY.json').write_text(json.dumps(dict(version=fields, native_files=files,
        system_packages=system_records, cargo_components=len(cargo_refs), wheel_components=len(wheel_seen),
        external_runtime=['Linux kernel','glibc (minimum symbol version in VERSION)']),ensure_ascii=False,indent=2)+'\n')
    print(f'Inventoried {len(files)} native files and {len(components)} dependency components.')


if __name__ == '__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('stage',type=Path)
    inventory(parser.parse_args().stage.resolve())
