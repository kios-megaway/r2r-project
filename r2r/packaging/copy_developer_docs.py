#!/usr/bin/env python3
"""Assemble maintained examples and recursively resolve their offline documents."""
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import unicodedata
from collections import deque
from pathlib import Path
from urllib.parse import unquote

LINK = re.compile(r'!?\[[^\]\n]*\]\((?:<([^>]+)>|([^\s)]+))(?:\s+"[^"]*")?\)')
TEXT = {'.md', '.py', '.cpp', '.hpp', '.h', '.yaml', '.yml', '.json', '.sh',
        '.msg', '.srv', '.action', '.txt', '.cmake', '.xml', '.toml', '.svg', '.png', '.jpg'}
EXCLUDED = {'__pycache__', '.pytest_cache', 'build', 'dist', 'logs', '.git',
            'node_modules', '.local', 'artifacts', 'courses', 'course'}


def public_file(path):
    return not (EXCLUDED.intersection(path.parts) or path.name.startswith('.') or
                path.suffix in {'.key', '.pem', '.p12', '.pfx', '.pyc'}) and (
                    path.suffix in TEXT or path.name in {'CMakeLists.txt', 'LICENSE', 'NOTICE', 'Makefile'})


def copy_examples(runtime, stage):
    """Use the public source set; generated output cannot enter via copytree."""
    result = subprocess.run(['git', '-c', 'safe.directory=' + str(runtime.parent), '-C', str(runtime), 'ls-files', '-z', '--cached',
                             '--others', '--exclude-standard', '--', 'examples'],
                            capture_output=True)
    if result.returncode == 0 and (runtime.parent / '.git').exists():
        candidates = [Path(os.fsdecode(name)) for name in result.stdout.split(b'\0') if name]
    else:  # Source archives have no Git metadata.
        candidates = [p.relative_to(runtime) for p in (runtime / 'examples').rglob('*') if p.is_file()]
    maintained = {p.parent.name for p in (runtime / 'examples').glob('*/README.md')}
    count = 0
    for rel in sorted(candidates):
        if len(rel.parts) < 3 or rel.parts[1] not in maintained or not public_file(rel):
            continue
        source = runtime / rel
        if not source.is_file():
            continue
        if not source.resolve().is_relative_to((runtime / 'examples').resolve()):
            raise ValueError('example symlink escapes examples: ' + str(rel))
        target = stage / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
        count += 1
    print(f'Included {len(maintained)} maintained examples, {count} source files.')


def document_lines(text, rewrite):
    lines, fence = [], None
    for line in text.splitlines(keepends=True):
        marker = re.match(r'^\s{0,3}(`{3,}|~{3,})', line)
        if marker:
            value = marker[1]
            if fence is None:
                fence = value
            elif value[0] == fence[0] and len(value) >= len(fence):
                fence = None
            lines.append(line)
        else:
            lines.append(line if fence else LINK.sub(rewrite, line))
    return ''.join(lines)


def copy_docs(runtime_root, stage, *, language="zh"):
    if language not in {"zh", "en"}:
        raise ValueError("Document language must be zh or en")
    workspace = runtime_root.parent
    handbook = workspace / 'docs/developer-guide'
    if not handbook.is_dir():
        raise ValueError('current developer handbook is missing: ' + str(handbook))
    stage.mkdir(parents=True, exist_ok=True)
    queue = deque(sorted(handbook.rglob('*.md')) +
                  sorted((runtime_root / 'docs/developer').glob('*.md')))
    english = workspace / 'docs/en'
    if english.is_dir():
        queue.extend(sorted(english.rglob('*.md')))
    # Examples, ROS and SDK documents also contain repository-relative links.
    for area in ('examples', 'ros2', 'sdk'):
        for target in sorted((stage / area).rglob('*.md')):
            rel = target.relative_to(stage)
            source = runtime_root / rel
            if source.is_file():
                queue.append(source)
    seen, records = set(), []
    aliases = {runtime_root / 'README.md': stage / 'docs/source/runtime-README.md',
               workspace / 'README.md': stage / 'docs/source/workspace-README.md',
               workspace / 'docs/README.md': stage / 'docs/source/workspace-docs-README.md',
               workspace / 'CONTRIBUTING.md': stage / 'docs/source/workspace-CONTRIBUTING.md'}

    for name in ('README.en.md', 'README.zh.md', 'CONTRIBUTING.en.md', 'SECURITY.en.md'):
        if (workspace / name).is_file():
            aliases[workspace / name] = stage / 'docs/source' / ('workspace-' + name)

    def destination(source):
        if source in aliases:
            return aliases[source]
        if not source.is_relative_to(workspace):
            raise ValueError('document link escapes source tree: ' + str(source))
        relative = source.relative_to(workspace)
        if EXCLUDED.intersection(relative.parts) or source.suffix in {'.key', '.pem', '.p12', '.pfx'}:
            raise ValueError('document references nonpublic material: ' + str(relative))
        return stage / source.relative_to(runtime_root if source.is_relative_to(runtime_root) else workspace)

    def include(source):
        target = destination(source)
        if source.is_dir():
            target.mkdir(parents=True, exist_ok=True)
            queue.extend(p for p in sorted(source.rglob('*.md')) if public_file(p.relative_to(workspace)))
        elif source.is_file() and (public_file(source.relative_to(workspace)) or source.name == 'VERSION'):
            if source.stat().st_size > 2 * 1024**2:
                raise ValueError('linked document is too large: ' + str(source))
            if source.suffix == '.md':
                queue.append(source)
            else:
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(source, target)
        else:
            raise ValueError('unavailable developer document link: ' + str(source))
        return target

    while queue:
        page = queue.popleft().resolve()
        if page in seen:
            continue
        seen.add(page)
        target = destination(page)
        target.parent.mkdir(parents=True, exist_ok=True)

        def rewrite(match):
            original = match[1] or match[2]
            if re.match(r'[a-zA-Z][\w+.-]*:', original) or original.startswith('#'):
                return match[0]
            name, sep, fragment = original.partition('#')
            name = unquote(name)
            source = ((workspace / name.lstrip('/')) if name.startswith('/') else page.parent / name).resolve()
            mapped = include(source)
            url = Path(os.path.relpath(mapped, target.parent)).as_posix()
            if sep:
                url += '#' + fragment
            if not match[1]:
                url = url.replace(' ', '%20')
            begin, end = match.span(1 if match[1] else 2)
            return match[0][:begin-match.start()] + url + match[0][end-match.start():]

        target.write_text(document_lines(page.read_text(encoding='utf-8'), rewrite), encoding='utf-8')
        records.append({'source': page.relative_to(workspace).as_posix(),
                        'path': target.relative_to(stage).as_posix(),
                        'source_sha256': hashlib.sha256(page.read_bytes()).hexdigest(),
                        'sha256': hashlib.sha256(target.read_bytes()).hexdigest()})
    version = (runtime_root / 'VERSION').read_text().strip()
    (stage / 'docs/README.md').write_text('# R2R 开发文档\n\n- [开发手册](developer-guide/README.md)\n'
        '- [开发速查指南](developer-guide/quick-reference.md)\n'
        '- [公共 SDK 接口](developer/api.md)\n'
        f'- [{version} 更新说明](developer/changes-{version}.md)\n', encoding='utf-8')
    if language == 'zh' and (english / 'developer-guide/README.md').is_file():
        with (stage / 'docs/README.md').open('a', encoding='utf-8') as index:
            index.write('- [English handbook](en/developer-guide/README.md)\n')
    if language == 'en':
        (stage / 'docs/README.md').write_text(
            '# R2R Documentation\n\n'
            '- [English handbook](en/developer-guide/README.md)\n'
            '- [Developer Quick Reference](en/developer-guide/quick-reference.md)\n'
            '- [Chinese handbook](developer-guide/README.md)\n', encoding='utf-8')
    (stage / 'docs/DOCUMENTS.json').write_text(json.dumps(
        {'version': version, 'language': language, 'documents': sorted(records, key=lambda r: r['path'])},
        ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
    print(f'Included {len(records)} recursively resolved offline documents.')


def anchors(text):
    result, counts = set(), {}
    def retain(match):
        return match[0]
    for line in document_lines(text, retain).splitlines():
        if not re.match(r'^#{1,6}\s+', line):
            continue
        title = re.sub(r'^#{1,6}\s+|\s+#+\s*$', '', line).strip().lower()
        title = re.sub(r'!?\[([^]]+)\]\([^)]+\)', r'\1', title)
        title = re.sub(r'<[^>]*>', '', title)
        slug = ''.join(c for c in title if c in '-_' or c.isspace() or unicodedata.category(c)[0] in 'LNM')
        slug = re.sub(r'\s', '-', slug)
        count = counts.get(slug, 0)
        counts[slug] = count + 1
        result.add(slug if count == 0 else f'{slug}-{count}')
    result.update(re.findall(r'<a\s+(?:name|id)=["\']([^"\']+)', text))
    return result


def check_links(stage):
    issues = []
    pages = list((stage / 'docs').rglob('*.md')) + list((stage / 'examples').rglob('*.md'))
    pages += [p for pattern in ('README*.md', 'QUICK_START*.md') for p in stage.glob(pattern)]
    for page in sorted(set(pages)):
        def check(match):
            url = match[1] or match[2]
            if re.match(r'[a-zA-Z][\w+.-]*:', url):
                return match[0]
            name, _, fragment = unquote(url).partition('#')
            target = (page.parent / name).resolve() if name else page.resolve()
            if not target.is_relative_to(stage) or not target.exists():
                issues.append(f'{page.relative_to(stage)}: {url}')
            elif fragment and target.suffix == '.md' and fragment not in anchors(target.read_text(encoding='utf-8')):
                issues.append(f'{page.relative_to(stage)}: missing heading {url}')
            return match[0]
        document_lines(page.read_text(encoding='utf-8'), check)
    if issues:
        raise ValueError('broken offline document links:\n' + '\n'.join(issues))
    print(f'Offline local-link gate passed ({len(set(pages))} pages).')


if __name__ == '__main__':
    runtime, stage = map(lambda s: Path(s).resolve(), sys.argv[1:3])
    if '--examples' in sys.argv[3:]:
        copy_examples(runtime, stage)
    else:
        language = 'zh'
        if '--language' in sys.argv[3:]:
            position = sys.argv.index('--language')
            if position + 1 >= len(sys.argv):
                raise SystemExit('--language requires zh or en')
            language = sys.argv[position + 1]
        copy_docs(runtime, stage, language=language)
        check_links(stage)
