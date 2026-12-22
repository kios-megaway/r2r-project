#!/usr/bin/env python3
"""Copy benchmark evidence to a portable, public JSON baseline."""
import argparse
import json
from pathlib import Path
import re

PERSONAL_PATH = re.compile(r'(?:/home/|/Users/|/root/)[^\s"\'\\]+')


def portable(value, workspace):
    if isinstance(value, str):
        value = workspace.sub('${WORKSPACE}', value)
        if PERSONAL_PATH.search(value):
            raise ValueError('baseline contains a personal path outside the workspace')
        return value
    if isinstance(value, list):
        return [portable(item, workspace) for item in value]
    if isinstance(value, dict):
        result = {portable(key, workspace): portable(item, workspace) for key, item in value.items()}
        if len(result) != len(value):
            raise ValueError('workspace normalization produced duplicate keys')
        return result
    return value


def export(source, output, workspace):
    # Match the entire directory component, never a sibling with a similar name.
    pattern = re.compile(re.escape(str(workspace.resolve())) + r'(?=$|[/\s:"\'])')
    data = portable(json.loads(source.read_text(encoding='utf-8')), pattern)
    output.write_text(json.dumps(data, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--workspace', type=Path, required=True)
    args = parser.parse_args()
    if args.source.resolve() == args.output.resolve():
        parser.error('write the public baseline to a separate file')
    try:
        export(args.source, args.output, args.workspace)
    except (OSError, ValueError) as error:
        parser.exit(1, f'{error}\n')
