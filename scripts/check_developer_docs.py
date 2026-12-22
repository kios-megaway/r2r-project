#!/usr/bin/env python3
"""Check developer documentation links, navigation and public example hygiene."""
from __future__ import annotations

import re
import sys
import unicodedata
from pathlib import Path
from urllib.parse import unquote

ROOT = Path(__file__).resolve().parents[1]
HANDBOOK = ROOT / 'docs/developer-guide'
LINK = re.compile(r'!?\[[^\]\n]*\]\((?:<([^>]+)>|([^\s)]+))(?:\s+"[^"]*")?\)')


def prose(text: str) -> str:
    """Ignore fenced examples when resolving Markdown navigation."""
    lines, fence = [], None
    for line in text.splitlines():
        marker = re.match(r'^\s{0,3}(`{3,}|~{3,})', line)
        if marker:
            value = marker[1]
            if fence is None:
                fence = value
            elif value[0] == fence[0] and len(value) >= len(fence):
                fence = None
            continue
        if fence is None:
            lines.append(line)
    return '\n'.join(lines)


def anchors(text: str) -> set[str]:
    result, counts = set(), {}
    for line in prose(text).splitlines():
        if not re.match(r'^#{1,6}\s+', line):
            continue
        title = re.sub(r'^#{1,6}\s+|\s+#+\s*$', '', line).strip().lower()
        title = re.sub(r'!?\[([^]]+)\]\([^)]+\)', r'\1', title)
        title = re.sub(r'<[^>]*>', '', title)
        slug = ''.join(ch for ch in title if ch in '-_' or ch.isspace()
                       or unicodedata.category(ch)[0] in 'LNM')
        slug = re.sub(r'\s', '-', slug)
        count = counts.get(slug, 0)
        counts[slug] = count + 1
        result.add(slug if count == 0 else f'{slug}-{count}')
    result.update(re.findall(r'<a\s+(?:name|id)=["\']([^"\']+)', text))
    return result


def check() -> int:
    handbooks = [HANDBOOK, ROOT / 'docs/en/developer-guide']
    pages = [page for book in handbooks for page in book.rglob('*.md')]
    pages += sorted((ROOT / 'docs/en').glob('*.md'))
    pages += sorted(ROOT.glob('*.en.md'))
    pages += sorted(ROOT.glob('*.zh.md'))
    pages += sorted((ROOT / 'docs/en/reference').rglob('*.md'))
    pages += [ROOT / 'README.md', ROOT / 'docs/README.md', ROOT / 'r2r/README.md']
    runtime = ROOT / 'r2r'
    pages += sorted(runtime.glob('*.md'))
    for folder in ('docs', 'examples', 'config', 'ros2', 'tests', 'workflow', 'poc',
                   'workspaces', 'primitives/cpp/example', 'deps/patches'):
        pages += sorted((runtime / folder).rglob('*.md'))
    for folder in ('studio', 'python_sdk', 'packaging', 'packaging/licenses'):
        pages += sorted((runtime / folder).glob('*.md'))
    # packaging/templates/README.md resolves against the ZIP root after export.
    # copy_developer_docs.py checks that layout, including the exported handbook.
    for folder in ('docs/guides', 'docs/architecture', 'docs/design', 'docs/reference', 'config', 'examples', 'tests'):
        pages += sorted((ROOT / folder).rglob('*.md'))
    pages += [ROOT / 'CONTRIBUTING.md', ROOT / 'SECURITY.md']
    pages = sorted(set(pages))
    failures, links, outgoing = [], 0, {}
    if all(book.is_dir() for book in handbooks):
        # Match topic and screenshot paths, not the wording of each translation.
        inventories = [{p.relative_to(book) for p in book.rglob('*') if p.is_file()
                        and p.suffix.lower() in {'.md', '.png', '.jpg', '.jpeg', '.svg', '.webp'}}
                       for book in handbooks]
        for i, book in enumerate(handbooks):
            for missing in sorted(inventories[1 - i] - inventories[i]):
                failures.append(f'{book.relative_to(ROOT) / missing}: missing bilingual counterpart')
    for page in pages:
        text = page.read_text()
        short = page.relative_to(ROOT)
        outgoing[page.resolve()] = set()
        for match in LINK.finditer(prose(text)):
            target = match[1] or match[2]
            if re.match(r'[a-zA-Z][\w+.-]*:', target):
                continue
            destination, _, fragment = unquote(target).partition('#')
            path = ((ROOT / destination.lstrip('/')) if destination.startswith('/')
                    else (page.parent / destination)).resolve() if destination else page.resolve()
            links += 1
            if not path.exists():
                failures.append(f'{short}: missing target {target}')
                continue
            outgoing[page.resolve()].add(path)
            if fragment and path.suffix == '.md' and fragment not in anchors(path.read_text()):
                failures.append(f'{short}: missing heading {target}')
        if any(book in page.parents for book in handbooks):
            if re.search(r'/(?:home|Users)/[A-Za-z0-9][^\s`"\']*', text):
                failures.append(f'{short}: replace local account paths with placeholders')
            if 'PRIVATE KEY-----' in text:
                failures.append(f'{short}: private key material in public documentation')
            for address in set(re.findall(r'(?<![\w.])(?:\d{1,3}\.){3}\d{1,3}(?![\w.])', text)):
                if address not in {'127.0.0.1', '0.0.0.0', '255.255.255.255'} and not address.startswith(
                        ('192.0.2.', '198.51.100.', '203.0.113.')):
                    failures.append(f'{short}: use a documentation address instead of {address}')
    visited, queue = set(), [(book / 'README.md').resolve() for book in handbooks]
    while queue:
        path = queue.pop()
        if path in visited:
            continue
        visited.add(path)
        queue.extend(outgoing.get(path, set()) - visited)
    for page in sorted(page for book in handbooks for page in book.rglob('*.md')):
        text = page.read_text()
        redirect = '本节已归入新的主题目录' in text or text.startswith('# 旧版数据格式资料')
        if not redirect and page.resolve() not in visited:
            failures.append(f'{page.relative_to(ROOT)}: not reachable from the handbook index')
    for message in failures:
        print(message, file=sys.stderr)
    print(f'Checked {len(pages)} pages and {links} local links: {len(failures)} issue(s).')
    return int(bool(failures))


if __name__ == '__main__':
    raise SystemExit(check())
