"""Discover source snapshots for both Python primitive authoring forms."""
from pathlib import Path


def discover_sources(directories):
    sources = []
    for directory in directories:
        directory = Path(directory)
        sources.extend((path, 'single-file') for path in directory.glob('R2R_*.py') if path.is_file())
        for package in directory.glob('R2R_*'):
            if not package.is_dir() or not (package / '__init__.py').is_file():
                continue
            source = package / 'primitive.py'
            sources.append((source if source.is_file() else package / '__init__.py', 'package'))
    return sorted(set(sources))
