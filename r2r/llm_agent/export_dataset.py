"""Export raw trace collections or reviewed decision-level SFT prompt/completion pairs.

--format raw (compatibility default) filters by legacy exclude/reward fields. It is
NOT a supervised fine-tuning dataset: negative examples may still be present.
--format sft uses separate versioned annotations; only approved decisions become
completion targets. See DATA_FORMAT.md for loss masking and provenance rules.
"""
from __future__ import annotations

import argparse
import glob
import json
import random
from pathlib import Path
from typing import Iterator, Optional


def iter_transcripts(input_glob: str) -> Iterator[dict]:
    for path in sorted(glob.glob(input_glob)):
        with open(path, "r", encoding="utf-8") as f:
            for line_no, line in enumerate(f, 1):
                line = line.strip()
                if not line:
                    continue
                try:
                    yield json.loads(line)
                except json.JSONDecodeError as e:
                    raise ValueError(f"{path}:{line_no} 不是合法 JSON: {e}") from e


def effective_reward(record: dict) -> Optional[float]:
    outcome = record.get("outcome", {})
    human = outcome.get("human_reward")
    if human is not None:
        return human
    return outcome.get("auto_reward")


def should_keep(record: dict) -> bool:
    outcome = record.get("outcome", {})
    if outcome.get("exclude", False):
        return False
    return effective_reward(record) is not None


def load_dataset(input_glob: str) -> list:
    """Reads all transcript, filters by manual calibration, and returns the list of records that you keep."""
    kept = []
    total = 0
    for record in iter_transcripts(input_glob):
        total += 1
        if should_keep(record):
            kept.append(record)
    dropped = total - len(kept)
    if dropped:
        print(f"[export_dataset] 共 {total} 条，过滤掉 {dropped} 条（exclude 或无有效 reward），"
              f"保留 {len(kept)} 条")
    return kept


def split_dataset(records: list, val_ratio: float, seed: int) -> tuple:
    """Retract in the planning chain to avoid subsequent attempts to carry a historical conversation leaking to the validation collection.

    The new records use root_context_id; the old records are returned to context_id, and there are no ID records in one group.
    val_ratio is the ratio of the chain; all attempts in a chain remain on the same side.
    """
    if not 0 <= val_ratio <= 1:
        raise ValueError("val_ratio 必须在 [0, 1] 内")
    groups = {}
    for index, record in enumerate(records):
        context = record.get("root_context_id") or record.get("context_id")
        key = ("context", context) if context else ("record", index)
        groups.setdefault(key, []).append(record)
    shuffled = list(groups.values())
    random.Random(seed).shuffle(shuffled)
    if not shuffled or val_ratio == 0:
        n_val = 0
    else:
        n_val = max(1, int(len(shuffled) * val_ratio))
    train = [record for group in shuffled[n_val:] for record in group]
    val = [record for group in shuffled[:n_val] for record in group]
    return train, val


def write_jsonl(records: list, path: str, *, exclusive: bool = False) -> None:
    with open(path, "x" if exclusive else "w", encoding="utf-8") as f:
        for r in records:
            f.write(json.dumps(r, ensure_ascii=False) + "\n")


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("input_glob", help="transcript JSONL 文件的 glob，如 'transcripts/*.jsonl'")
    p.add_argument("--out-train", default="dataset_train.jsonl")
    p.add_argument("--out-val", default="dataset_val.jsonl")
    p.add_argument("--val-ratio", type=float, default=0.1, help="验证集的重规划链比例，范围 [0, 1]")
    p.add_argument("--seed", type=int, default=42)
    p.add_argument("--format", choices=("raw", "sft"), default="raw",
                   help="raw: legacy trace collection (NOT SFT); sft: decision prompt/completion pairs")
    p.add_argument("--annotations", help="separate annotation JSONL glob")
    p.add_argument("--include-auto-completed", action="store_true",
                   help="SFT only: opt in to weak labels from unreviewed completed decisions")
    args = p.parse_args()

    try:
        inputs = glob.glob(args.input_glob)
        if not inputs:
            raise ValueError("no input files matched")
        destinations = [Path(args.out_train).resolve(), Path(args.out_val).resolve()]
        if destinations[0] == destinations[1] or any(p.exists() for p in destinations):
            raise ValueError("output paths must be distinct and new; raw traces/reviews are never overwritten")
        if args.format == "sft":
            from training_data import build_sft_samples
            if not args.annotations and not args.include_auto_completed:
                raise ValueError("SFT requires --annotations (or explicit --include-auto-completed weak labels)")
            if args.annotations and not glob.glob(args.annotations):
                raise ValueError("no annotation files matched")
            annotations = list(iter_transcripts(args.annotations)) if args.annotations else []
            records = build_sft_samples(list(iter_transcripts(args.input_glob)), annotations,
                                        include_auto_completed=args.include_auto_completed)
            if not records:
                raise ValueError("no eligible SFT samples: reviews must be approved with plan_quality=correct")
        else:
            if args.annotations or args.include_auto_completed:
                raise ValueError("annotation selection is only available with --format sft")
            print("[export_dataset] raw mode: execution traces, not supervised training targets")
            records = load_dataset(args.input_glob)
        train, val = split_dataset(records, args.val_ratio, args.seed)
        for path in destinations:
            path.parent.mkdir(parents=True, exist_ok=True)
        write_jsonl(train, str(destinations[0]), exclusive=True)
        write_jsonl(val, str(destinations[1]), exclusive=True)
        print(f"[export_dataset] format={args.format}, train={len(train)} -> {args.out_train}, "
              f"val={len(val)} -> {args.out_val}")
    except (ValueError, OSError) as error:
        p.error(str(error))


if __name__ == "__main__":
    main()
