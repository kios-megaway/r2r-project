"""Verify ordered results and show which compute instances contributed."""
import argparse
from collections import Counter
import json
from pathlib import Path
import statistics


def inspect(path, expected_count, min_executors=1):
    rows = [json.loads(line) for line in Path(path).read_text().splitlines() if line.strip()]
    if len(rows) != expected_count:
        raise ValueError(f'expected {expected_count} results, got {len(rows)}')
    if [row['sample_id'] for row in rows] != list(map(str, range(expected_count))):
        raise ValueError('results contain a gap, duplicate, or out-of-order frame')
    owners = {row['aggregator'] for row in rows}
    if len(owners) != 1:
        raise ValueError('this case expects one retained-input owner')
    executors = Counter(row['executor'] for row in rows)
    if len(executors) < min_executors:
        raise ValueError(f'expected at least {min_executors} contributing instances, got {len(executors)}')
    return dict(verified=True, frames=len(rows), owner=next(iter(owners)),
                executor_frames=dict(executors), e2e_p50_ms=statistics.median(row['e2e_ms'] for row in rows))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('results')
    parser.add_argument('--count', type=int, default=60)
    parser.add_argument('--min-executors', type=int, default=1)
    args = parser.parse_args()
    print(json.dumps(inspect(args.results, args.count, args.min_executors), indent=2))
