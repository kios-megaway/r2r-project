#!/usr/bin/env python3
"""Verify a release against a single workspace commit."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
from urllib.parse import urlsplit
import zipfile

from build_source_release import build

ROOT = Path(__file__).resolve().parents[1]


def git(directory, *args, env=None):
    return subprocess.check_output(['git', '-C', str(directory), *args], env=env, text=True).strip()


def identity(directory, ref='HEAD', *, env=None):
    commit = git(directory, 'rev-parse', '--verify', ref + '^{commit}', env=env)
    git(directory, 'cat-file', '-e', commit + ':r2r/VERSION', env=env)
    return commit, commit


def sha256(path, *, compressed=False):
    digest = hashlib.sha256()
    opener = gzip.open if compressed else open
    with opener(path, 'rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


def verify_packages(directory, commit, runtime, *, root=ROOT):
    if runtime != commit:
        raise ValueError('runtime and workspace must use the same commit')
    version = git(root, 'show', commit + ':r2r/VERSION')
    stem = f'r2r-{version}'
    source = directory / (stem + '-source.tar.gz')
    provenance = json.loads(source.with_suffix('.gz.json').read_text())
    expected_source = {'version': version, 'workspace_commit': commit, 'runtime_commit': runtime,
                       'archive': source.name, 'sha256': sha256(source)}
    for key, expected in expected_source.items():
        if provenance.get(key) != expected:
            raise ValueError(f'{source.name} provenance mismatch: {key}')
    # Compare decompressed archives to ignore Python/zlib gzip differences.
    with tempfile.TemporaryDirectory(prefix='r2r-source-') as tmp:
        build(Path(tmp), commit, root=root)
        if sha256(source, compressed=True) != sha256(Path(tmp) / source.name, compressed=True):
            raise ValueError(f'{source.name} contents differ from {commit} and {runtime}')
    # Allow config examples from both configuration trees, including handbook references.
    config_files = set(git(root, 'ls-tree', '-r', '--name-only', commit, 'config').splitlines())
    config_files.update(path.removeprefix('r2r/') for path in git(
        root, 'ls-tree', '-r', '--name-only', commit, 'r2r/config').splitlines())
    config_dirs = {'config/'}
    for config_file in config_files:
        config_dirs.update(parent.as_posix() + '/' for parent in Path(config_file).parents if parent != Path('.'))
    public_config_paths = config_files | config_dirs
    files = [source]
    for arch, machine in (('x86_64', 62), ('aarch64', 183)):
        name = f'{stem}-linux-{arch}'
        archive = directory / (name + '.zip')
        with zipfile.ZipFile(archive) as package:
            values = dict(line.split('=', 1) for line in package.read(name + '/VERSION').decode().splitlines())
            expected = {'r2r_version': version, 'source_commit': runtime, 'workspace_commit': commit, 'arch': arch}
            if any(values.get(key) != value for key, value in expected.items()):
                raise ValueError(f'{archive.name} was not built from {runtime} for {arch}')
            prefix = name + '/'
            for entry in package.namelist():
                if entry.startswith(prefix + 'config/') and entry[len(prefix):] not in public_config_paths:
                    raise ValueError(f'{archive.name} includes a non-distributable configuration entry: {entry}')
            with package.open(name + '/bin/r2r_daemon') as binary:
                header = binary.read(20)
            if header[:6] != b'\x7fELF\x02\x01' or int.from_bytes(header[18:20], 'little') != machine:
                raise ValueError(f'{archive.name} contains a Daemon of a different architecture')
            bad_entry = package.testzip()
            if bad_entry:
                raise ValueError(f'{archive.name} failed its integrity check: {bad_entry}')
        files.append(archive)
    wheel = directory / f'r2r_sdk-{version}-py3-none-any.whl'
    with zipfile.ZipFile(wheel) as package:
        # The wheel version alone cannot distinguish builds from two untagged commits.
        prefix = 'r2r/python_sdk/'
        expected_files = {name[len(prefix):] for name in git(
            root, 'ls-tree', '-r', '--name-only', commit, prefix + 'r2r').splitlines()
            if name.endswith(('.py', '.json'))}
        if expected_files != {name for name in package.namelist() if name.startswith('r2r/')}:
            raise ValueError(f'{wheel.name} SDK files differ from {runtime}')
        for name in expected_files:
            source_bytes = subprocess.check_output(['git', '-C', str(root), 'show', commit + ':' + prefix + name])
            if package.read(name) != source_bytes:
                raise ValueError(f'{wheel.name} SDK file differs from {runtime}: {name}')
        metadata = package.read(f'r2r_sdk-{version}.dist-info/METADATA').decode().splitlines()
        if f'Version: {version}' not in metadata or 'Name: r2r-sdk' not in metadata:
            raise ValueError(f'{wheel.name} has unexpected project metadata')
        bad_entry = package.testzip()
        if bad_entry:
            raise ValueError(f'{wheel.name} failed its integrity check: {bad_entry}')
    files.append(wheel)
    return {'version': version, 'workspace_commit': commit, 'runtime_commit': runtime,
            'artifacts': {path.name: sha256(path) for path in files}}


def verify_public(url, ref, expected):
    remote = urlsplit(url)
    if remote.scheme != 'https' or not remote.hostname or remote.username is not None or remote.query:
        raise ValueError('anonymous release verification requires a credential-free HTTPS origin')
    # Use a blank Git config and disable prompts.
    env = {key: value for key, value in os.environ.items() if not key.startswith(('GIT_', 'SSH_'))}
    env.update(GIT_CONFIG_NOSYSTEM='1', GIT_CONFIG_GLOBAL=os.devnull, GIT_TERMINAL_PROMPT='0',
               GIT_ALLOW_PROTOCOL='https', GIT_ASKPASS='/bin/false', SSH_ASKPASS='/bin/false')
    with tempfile.TemporaryDirectory(prefix='r2r-public-') as tmp:
        # Prevent Git's HTTP transport from consulting the caller's .netrc.
        env.update(HOME=tmp, CURL_HOME=tmp, XDG_CONFIG_HOME=str(Path(tmp) / '.config'))
        checkout = Path(tmp) / 'source'
        git(tmp, '-c', 'credential.helper=', 'clone', '--quiet', '--branch', ref, url,
            str(checkout), env=env)
        if identity(checkout, env=env) != expected:
            raise ValueError(f'public ref {ref} does not check out the requested repository commit')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path, help='directory containing the source, ZIPs and SDK wheel')
    parser.add_argument('--commit', default='HEAD')
    parser.add_argument('--public-ref', help='also test anonymous cloning of this branch or tag')
    args = parser.parse_args()
    try:
        commit, runtime = identity(ROOT, args.commit)
        manifest = verify_packages(args.directory, commit, runtime)
        if args.public_ref:
            verify_public(git(ROOT, 'config', '--local', '--get', 'remote.origin.url'), args.public_ref, (commit, runtime))
            manifest['public_ref'] = args.public_ref
    except (OSError, EOFError, ValueError, KeyError, subprocess.CalledProcessError, zipfile.BadZipFile) as error:
        parser.exit(1, f'Release verification failed: {error}\n')
    print(json.dumps(manifest, indent=2))


if __name__ == '__main__':
    main()
