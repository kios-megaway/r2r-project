"""Create/validate separate decision reviews without editing raw execution traces."""
from __future__ import annotations

import argparse
import glob
from pathlib import Path

from export_dataset import iter_transcripts, write_jsonl
from training_data import annotation_templates, index_records, latest_annotations


def read_records(pattern: str) -> list:
    if not glob.glob(pattern):
        raise ValueError(f"no JSONL files match: {pattern}")
    return list(iter_transcripts(pattern))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    init = commands.add_parser("init", help="create pending reviews, one per owned assistant decision")
    init.add_argument("raw_glob")
    init.add_argument("--output", required=True)
    validate = commands.add_parser("validate", help="validate raw traces, source references and annotation revisions")
    validate.add_argument("raw_glob")
    validate.add_argument("annotation_glob")
    args = parser.parse_args()
    try:
        records = read_records(args.raw_glob)
        if args.command == "init":
            reviews = annotation_templates(records)
            if not reviews:
                raise ValueError("no assistant decisions available for annotation")
            target = Path(args.output)
            if target.exists():
                raise ValueError("annotation output already exists; refusing to overwrite raw/review data")
            target.parent.mkdir(parents=True, exist_ok=True)
            write_jsonl(reviews, str(target), exclusive=True)
            print(f"Created {len(reviews)} pending reviews -> {target}")
        else:
            reviews = latest_annotations(read_records(args.annotation_glob), index_records(records))
            print(f"Valid: {len(records)} raw records, {len(reviews)} latest decision reviews")
    except (ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
