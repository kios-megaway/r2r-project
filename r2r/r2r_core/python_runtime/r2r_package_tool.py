"""Offline Python primitive staging and archives. Never imports primitive code.

The CLI validates the extracted declaration with the public C++ spec validator.
This module uses only the Python standard library, including in release bundles.
"""
import ast
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import stat
import sys
import tarfile
import tempfile

MAX_ENTRIES = 10000
MAX_BYTES = 2 * 1024**3


def literal(node, names):
    """Read declaration literals and module constants without eval or imports."""
    if isinstance(node, ast.Name) and node.id in names:
        return names[node.id]
    if isinstance(node, ast.Dict):
        result = {}
        for key, value in zip(node.keys, node.values):
            if key is None:
                result.update(literal(value, names))
            else:
                result[literal(key, names)] = literal(value, names)
        return result
    if isinstance(node, (ast.List, ast.Tuple)):
        return [literal(value, names) for value in node.elts]
    return ast.literal_eval(node)


def declarations(path):
    raw = path.read_bytes()
    # compile validates syntax/context but does not run the resulting code.
    compile(raw, str(path), 'exec', dont_inherit=True)
    tree = ast.parse(raw, filename=str(path))
    names = {}
    found = []
    for node in tree.body:
        if isinstance(node, (ast.Assign, ast.AnnAssign)):
            try:
                value = literal(node.value, names)
                for target in node.targets if isinstance(node, ast.Assign) else [node.target]:
                    if isinstance(target, ast.Name):
                        names[target.id] = value
            except (ValueError, TypeError, KeyError):
                # A dynamic reassignment must not reuse an earlier literal value.
                for target in node.targets if isinstance(node, ast.Assign) else [node.target]:
                    if isinstance(target, ast.Name):
                        names.pop(target.id, None)
        if not isinstance(node, (ast.ClassDef, ast.FunctionDef)):
            continue
        for decorator in node.decorator_list:
            if not isinstance(decorator, ast.Call):
                continue
            func = decorator.func
            if not ((isinstance(func, ast.Attribute) and func.attr == 'primitive') or
                    (isinstance(func, ast.Name) and func.id == 'primitive')):
                continue
            try:
                kwargs = {kw.arg: literal(kw.value, names) for kw in decorator.keywords}
                if None in kwargs or decorator.args:
                    raise ValueError('use named decorator arguments')
                spec = dict(kwargs.get('spec') or {})
                spec['id'] = kwargs['name']
                spec.setdefault('cost', kwargs.get('cost', 0.5))
                spec.setdefault('lang', 'python')
                for key in ('author', 'version', 'compatible'):
                    if kwargs.get(key) is not None:
                        spec[key] = kwargs[key]
                for key in ('stream_inputs', 'stream_outputs'):
                    value = kwargs.get(key) if isinstance(node, ast.ClassDef) else None
                    spec[key] = value if isinstance(value, list) else []
                if type(kwargs.get('request_handler', False)) is not bool:
                    raise ValueError('request_handler must be boolean')
                if kwargs.get('request_handler'):
                    if not isinstance(node, ast.FunctionDef) or 'request_schema' not in spec:
                        raise ValueError('request_handler=True requires a function and explicit request_schema')
                    if 'supports_service' in spec and spec['supports_service'] is not True:
                        raise ValueError('supports_service must match request_handler=True')
                    if spec.get('operation_protocol', 'r2r.operation.v1') != 'r2r.operation.v1':
                        raise ValueError('request_handler=True requires operation_protocol r2r.operation.v1')
                    spec['supports_service'] = True
                    spec.setdefault('operation_protocol', 'r2r.operation.v1')
                spec['spec_declared'] = True
                # Capability validation/execution still uses the runtime class.
                found.append(spec)
            except (ValueError, TypeError, KeyError) as exc:
                raise ValueError(f'{path.name}: declaration must use static literals or module constants: {exc}') from exc
    return found


def checked_tree(root):
    count, total = 1, 0
    for current, directories, files in os.walk(root, followlinks=False):
        if any(name.endswith('.tokens.json') for name in files):
            raise ValueError('interaction credentials must not be included in a primitive package')
        directories[:] = [name for name in directories if name not in ('__pycache__', '.git')]
        for name in directories + files:
            path = Path(current, name)
            mode = path.lstat().st_mode
            if not (stat.S_ISDIR(mode) or stat.S_ISREG(mode)):
                raise ValueError(f'package links and special files are unsupported: {path}')
            count += 1
            total += path.stat().st_size if path.is_file() else 0
            if count > MAX_ENTRIES or total > MAX_BYTES:
                raise ValueError('package exceeds entry or size limit')
            if path.suffix == '.py':
                compile(path.read_bytes(), str(path), 'exec', dont_inherit=True)


def describe(root):
    specs = []
    for name in ('__init__.py', 'primitive.py'):
        path = root / name
        if path.is_file():
            specs.extend(declarations(path))
    if len(specs) != 1:
        raise ValueError('expected one @r2r.primitive declaration in __init__.py or primitive.py')
    return specs[0]


def prepare(source, target):
    source, target = Path(source), Path(target)
    if source.is_symlink():
        raise ValueError('primitive source must not be a symlink')
    if source.is_file() and source.suffix == '.py':
        name = source.stem
        root = target / name
        root.mkdir(parents=True)
        tree = ast.parse(source.read_bytes(), filename=str(source))
        if any(isinstance(node, ast.ImportFrom) and node.level for node in ast.walk(tree)):
            raise ValueError('single-file primitives cannot use relative imports; use a package directory')
        shutil.copyfile(source, root / '__init__.py')
        form = 'single-file'
    elif source.is_dir():
        name = source.name
        root = target / name
        checked_tree(source)
        shutil.copytree(source, root, ignore=shutil.ignore_patterns('__pycache__', '*.pyc', '*.pyo', '.git'))
        form = 'package'
    else:
        raise ValueError('expected a Python .py file or primitive package directory')
    if not (root / '__init__.py').is_file():
        raise ValueError('package is missing __init__.py')
    checked_tree(root)
    spec = describe(root)
    if not isinstance(spec.get('id'), str) or name not in (spec['id'].replace('.', '_'), spec['id'].replace('.', '_') + '@' + spec.get('version', '')):
        raise ValueError('primitive id does not match source filename/package directory')
    if spec.get('lang') != 'python':
        raise ValueError('Python source must declare lang: python')
    (target / 'description.json').write_text(json.dumps({'name': name, 'spec': spec, 'form': form}, allow_nan=False), encoding='utf-8')


def unpack(archive, target):
    archive, target = Path(archive), Path(target)
    sidecar = Path(str(archive) + '.sha256')
    if sidecar.exists():
        expected = sidecar.read_text().split()
        if not expected or checksum(archive) != expected[0]:
            raise ValueError('package checksum mismatch')
    with tarfile.open(archive, 'r:gz') as tar:
        tops, names, total, members = set(), set(), 0, []
        # Stop at the limit instead of first materializing an unbounded archive.
        for member in tar:
            path = PurePosixPath(member.name)
            if (path.is_absolute() or '..' in path.parts or not path.parts or
                    '\\' in member.name or not (member.isdir() or member.isfile())):
                raise ValueError('unsafe archive path or entry type')
            if path in names:
                raise ValueError('duplicate archive member')
            names.add(path)
            tops.add(path.parts[0])
            total += member.size
            members.append(member)
            if len(members) > MAX_ENTRIES or member.size < 0 or total > MAX_BYTES:
                raise ValueError('archive exceeds entry or size limit')
        if len(tops) != 1 or not next(iter(tops)).startswith('R2R_'):
            raise ValueError('expected a single R2R_ package directory')
        for member in members:
            path = target.joinpath(*PurePosixPath(member.name).parts)
            if member.isdir():
                path.mkdir(parents=True, exist_ok=True)
            else:
                path.parent.mkdir(parents=True, exist_ok=True)
                with tar.extractfile(member) as src, path.open('xb') as dst:
                    shutil.copyfileobj(src, dst)
                path.chmod(member.mode & 0o755)
        root = target / next(iter(tops))
        if not root.is_dir() or not (root / '__init__.py').is_file():
            raise ValueError('package is missing __init__.py')
        checked_tree(root)
        spec = describe(root)
        (target / 'description.json').write_text(json.dumps({'name': root.name, 'spec': spec, 'form': 'package'}, allow_nan=False), encoding='utf-8')


def checksum(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


def pack(root, output):
    root, output = Path(root), Path(output)
    checked_tree(root)
    # Construct both outputs completely before publishing either.
    with tempfile.TemporaryDirectory(prefix='.r2r-pack-', dir=output.parent) as tmp:
        archive = Path(tmp, 'package.tar.gz')
        with tarfile.open(archive, 'w:gz') as tar:
            tar.add(root, arcname=root.name)
        sidecar = Path(tmp, 'package.sha256')
        sidecar.write_text(f'{checksum(archive)}  {output.name}\n', encoding='utf-8')
        os.replace(archive, output)
        os.replace(sidecar, Path(str(output) + '.sha256'))


def main():
    operation, source, target = sys.argv[1:]
    {'prepare': prepare, 'unpack': unpack, 'pack': pack}[operation](source, target)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, SyntaxError, tarfile.TarError, TypeError, KeyError) as exc:
        print(f'Python primitive: {exc}', file=sys.stderr)
        sys.exit(1)
