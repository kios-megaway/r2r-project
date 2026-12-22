#!/usr/bin/env python3
"""Archive one commit including the runtime, SDK, and developer guides."""
import argparse
import hashlib
import gzip
import json
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def git(repo, *args):
    return subprocess.check_output(['git', '-C', str(repo), *args])


def build(output, commit='HEAD', *, root=ROOT):
    outer = git(root, 'rev-parse', '--verify', commit + '^{commit}').decode().strip()
    version = git(root, 'show', outer + ':r2r/VERSION').decode().strip()
    output.mkdir(parents=True, exist_ok=True)
    archive = output / ('r2r-' + version + '-source.tar.gz')
    prefix = 'r2r-' + version + '-source/'
    epoch = int(git(root, 'show', '-s', '--format=%ct', outer).decode().strip())
    data = git(root, 'archive', '--format=tar', '--prefix=' + prefix, outer)
    with archive.open('wb') as raw, gzip.GzipFile(filename='', fileobj=raw, mode='wb', mtime=epoch) as compressed:
        compressed.write(data)
    record = dict(version=version, workspace_commit=outer, runtime_commit=outer,
                  archive=archive.name, sha256=hashlib.sha256(archive.read_bytes()).hexdigest())
    (output / (archive.name + '.json')).write_text(json.dumps(record, indent=2)+'\n')
    (output / (archive.name + '.sha256')).write_text(record['sha256'] + '  ' + archive.name + '\n')
    return record


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', default=ROOT/'artifacts/releases', type=Path)
    parser.add_argument('--commit', default='HEAD')
    args = parser.parse_args()
    print(json.dumps(build(args.output.resolve(), args.commit), indent=2))
