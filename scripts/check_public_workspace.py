#!/usr/bin/env python3
"""Check source candidates and the Git index against public workspace boundaries."""
from __future__ import annotations

import argparse
from dataclasses import dataclass
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
PRIVATE_DIRECTORIES = frozenset({
    '.local', '.claude', '.impeccable', 'archive', 'artifacts', 'test_reports',
    'test_logs', 'configs', 'tasks', 'primitives', 'lab-backend', 'lab-workbench',
    'lincoverse-web', 'media', 'r2r-v050',
})
PRIVATE_DOCS = frozenset({'curriculum', 'planning', 'reports', 'testing', 'handoffs'})
GENERATED_PARTS = frozenset({
    '.git', '.local', '.venv', 'venv', 'venvs', 'node_modules', '__pycache__', '.pytest_cache',
    '.ruff_cache', 'CMakeFiles', 'Testing', 'dist', 'build', 'build-e2e',
})
SECRET_SUFFIXES = frozenset({'.key', '.pem', '.p12', '.pfx', '.pyc', '.pyo',
                             '.onnx', '.pt', '.pth', '.safetensors'})
ARCHIVE_SUFFIXES = frozenset({'.zip', '.tar', '.tgz', '.gz', '.7z', '.rar'})
BINARY_SUFFIXES = frozenset({'.so', '.dll', '.dylib', '.o', '.a', '.exe'})
STATE_SUFFIXES = frozenset({'.log', '.sqlite', '.sqlite3', '.db', '.pcap', '.pcapng'})
KEY = re.compile(rb'-----BEGIN (?:RSA |EC |OPENSSH |DSA |ENCRYPTED )?PRIVATE KEY-----')
PERSONAL_PATH = re.compile(rb'(?<![A-Za-z0-9_/$])/(?:home|Users|media)/(?!\.\.\.(?:/|[\s`"\']))[A-Za-z0-9_.-]+(?:/|(?=[\s`"\']))')
URL_CREDENTIAL = re.compile(rb'(?i)\b(?:https?|ssh)://[^\s/@:]+:[^\s/@]+@')
TOKEN = re.compile(rb'\b(?:gh[pousr]_[A-Za-z0-9]{30,}|github_pat_[A-Za-z0-9_]{40,}|AKIA[A-Z0-9]{16}|sk-proj-[A-Za-z0-9_-]{40,})\b')
PASSWORD_DEFAULT = re.compile(rb'(?i)\b(?:[A-Z_]*(?:PASSWORD|PASSWD|_PW))\s*=\s*["\']?\$\{[^}\n]*:-([^}\n]+)\}')
IP = re.compile(r'(?<![\w.])(?:\d{1,3}\.){3}\d{1,3}(?![\w.])')


@dataclass(frozen=True)
class SourceFile:
    path: str
    mode: str
    data: bytes


def git(root: Path, *args: str) -> bytes:
    return subprocess.check_output(['git', '-C', str(root), *args], stderr=subprocess.PIPE)


def candidate_paths(root: Path, staged: bool) -> list[str]:
    args = ['ls-files', '-z', '--cached']
    if not staged:
        args += ['--others', '--exclude-standard']
    return sorted({p for p in git(root, *args).decode().split('\0') if p})


def source_files(root: Path, staged: bool) -> list[SourceFile]:
    modes = {}
    for record in git(root, 'ls-files', '--stage', '-z').split(b'\0'):
        if not record:
            continue
        meta, name = record.split(b'\t', 1)
        mode, oid, stage = meta.decode().split()
        if stage != '0':
            raise ValueError('unmerged index entry: ' + name.decode())
        modes[name.decode()] = (mode, oid)
    files = []
    for name in candidate_paths(root, staged):
        path = root / name
        mode, oid = modes.get(name, ('100644', ''))
        if mode == '160000':
            files.append(SourceFile(name, mode, b''))
            continue
        if staged:
            data = git(root, 'cat-file', 'blob', oid)
        elif path.is_symlink():
            data = str(path.readlink()).encode()
            mode = '120000'
        elif path.is_file():
            data = path.read_bytes()
        else:
            continue
        files.append(SourceFile(name, mode, data))
    return files


def path_issues(name: str, runtime: bool) -> list[str]:
    p = PurePosixPath(name)
    issues = []
    if not runtime:
        if p.parts[0] in PRIVATE_DIRECTORIES or (
                len(p.parts) > 1 and p.parts[0] == 'docs' and p.parts[1] in PRIVATE_DOCS):
            issues.append('private or retired workspace directory')
        if name == 'r2r_security_config.yaml':
            issues.append('retired root security configuration')
        if p.parts[0] == 'config' and len(p.parts) > 1 and p.name != 'README.md' and '.example.' not in p.name:
            issues.append('workspace config must be an example template')
    if any(part in GENERATED_PARTS for part in p.parts[:-1]):
        # This migration fixture is source code registered for a named environment.
        if not (not runtime and name == 'examples/migration_demo/venvs/compute/primitives/R2R_Demo_Stats.py'):
            issues.append('generated environment or build directory')
    if p.suffix.lower() in SECRET_SUFFIXES | STATE_SUFFIXES | ARCHIVE_SUFFIXES:
        issues.append('credential, model, capture or generated output file')
    if p.suffix.lower() in BINARY_SUFFIXES:
        issues.append('unreviewed compiled binary')
    if p.name.startswith('.env') and p.name not in {'.env.example', '.env.sample'}:
        issues.append('local environment file')
    if '.local.' in p.name or p.name in {'id_rsa', 'id_ed25519'} or 'certs' in p.parts[:-1]:
        issues.append('local configuration or credential directory')
    if runtime and p.parts[0] == 'config' and p.name.startswith('.'):
        issues.append('generated hidden runtime configuration')
    return issues


def content_issues(name: str, data: bytes, runtime: bool) -> list[str]:
    issues = []
    if KEY.search(data):
        issues.append('private key marker')
    if b'\0' in data:
        return issues
    path_data = data
    if runtime and name == 'deps/zenoh-cpp/.github/workflows/release.yml':
        path_data = path_data.replace(b'/home/' + b'data/httpd/download.eclipse.org/zenoh/zenoh-cpp', b'<upstream-release-directory>')
    if runtime and name == 'llm_agent/tests/test_task_goals.py':
        path_data = path_data.replace(b'/home/' + b'test', b'/tmp/test')
    if PERSONAL_PATH.search(path_data):
        issues.append('personal absolute path')
    credential_data = data
    if runtime and name in {'llm_agent/tests/test_flow_assets.py', 'studio/tests/test_runtime_bridge.py'}:
        credential_data = credential_data.replace(b'https://' + b'user:secret@host', b'https://host').replace(b'http://' + b'u:p@host', b'http://host')
    if runtime and name == 'r2r_core/tests/test_model_arbitration.py':
        credential_data = credential_data.replace(b'http://' + b'user:password@host/chat', b'http://host/chat')
    if URL_CREDENTIAL.search(credential_data):
        issues.append('credentials embedded in URL')
    if TOKEN.search(data):
        issues.append('potential access token')
    if any(m[1].strip(b'"\' ') for m in PASSWORD_DEFAULT.finditer(data)):
        issues.append('hardcoded remote password default')
    if not runtime and name.startswith(('config/', 'docs/developer-guide/')):
        text = data.decode('utf-8', errors='replace')
        for address in IP.findall(text):
            numbers = [int(v) for v in address.split('.')]
            if max(numbers) > 255:
                continue
            if address in {'0.0.0.0', '127.0.0.1', '255.255.255.255'}:
                continue
            if address.startswith(('192.0.2.', '198.51.100.', '203.0.113.')):
                continue
            issues.append('non-documentation network address')
            break
    return issues


def inspect(root: Path, runtime: bool, staged: bool) -> tuple[list[str], int]:
    problems = []
    entries = source_files(root, staged)
    lookup = {entry.path: entry for entry in entries}
    for entry in entries:
        is_runtime = runtime or entry.path.startswith('r2r/')
        name = entry.path if runtime else entry.path.removeprefix('r2r/')
        reasons = path_issues(name, is_runtime)
        if entry.mode == '160000':
            reasons.append('unexpected nested Git repository')
        elif entry.mode == '120000':
            target = entry.data.decode(errors='replace')
            if PurePosixPath(target).is_absolute() or not (root / entry.path).parent.joinpath(target).resolve().is_relative_to(root.resolve()):
                reasons.append('symlink outside repository')
        else:
            reasons += content_issues(name, entry.data, is_runtime)
        for reason in reasons:
            problems.append(f'{"r2r/" if runtime else ""}{entry.path}: {reason}')
    if not runtime:
        if '.gitmodules' in lookup:
            problems.append('expected a self-contained workspace without .gitmodules')
        for required in ('r2r/VERSION', 'r2r/CMakeLists.txt', 'r2r/python_sdk/r2r/core.py'):
            if required not in lookup:
                problems.append(required + ': missing runtime source')
        for required in ('README.md', 'CONTRIBUTING.md', 'SECURITY.md', 'LICENSE', 'NOTICE',
                         'config/README.md', 'config/node.example.yaml',
                         'config/manifest.example.yaml', 'config/tasks.example.yaml'):
            if required not in lookup:
                problems.append(required + ': missing public entry point')
    return problems, len(entries)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, default=ROOT)
    parser.add_argument('--staged', action='store_true', help='Inspect actual index blobs, including staged deletions')
    args = parser.parse_args()
    root = args.root.resolve()
    problems, count = [], 0
    try:
        problems, count = inspect(root, False, args.staged)
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        print('Unable to inspect public workspace: ' + str(exc), file=sys.stderr)
        return 2
    for problem in problems:
        print(problem, file=sys.stderr)
    print(f'Checked {count} {"staged" if args.staged else "candidate"} entries in the workspace: {len(problems)} issue(s).')
    return int(bool(problems))


if __name__ == '__main__':
    raise SystemExit(main())
