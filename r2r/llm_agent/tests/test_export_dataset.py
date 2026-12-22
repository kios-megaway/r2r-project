import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from export_dataset import effective_reward, load_dataset, should_keep, split_dataset, write_jsonl


class ExportTests(unittest.TestCase):
    def test_reward_override_and_filtering(self):
        self.assertEqual(effective_reward({"outcome": {"human_reward": 0, "auto_reward": 1}}), 0)
        self.assertFalse(should_keep({"outcome": {"exclude": True, "auto_reward": 1}}))
        self.assertFalse(should_keep({"outcome": {"auto_reward": None}}))
        self.assertTrue(should_keep({"outcome": {"auto_reward": None, "human_reward": .5}}))

    def test_ratio_boundaries(self):
        records = [{"id": i} for i in range(4)]
        self.assertEqual(tuple(map(len, split_dataset(records, 0, 42))), (4, 0))
        self.assertEqual(tuple(map(len, split_dataset(records, 1, 42))), (0, 4))
        self.assertEqual(split_dataset([], .1, 42), ([], []))
        for ratio in (-.1, 1.1, float("nan")):
            with self.assertRaises(ValueError): split_dataset(records, ratio, 42)

    def test_replan_chains_never_cross_split(self):
        records = [{"context_id": f"{root}-{i}", "root_context_id": root}
                   for root in ("a", "b", "c", "d") for i in range(3)]
        train, val = split_dataset(records, .5, 42)
        self.assertEqual((len(train), len(val)), (6, 6))
        self.assertFalse({r["root_context_id"] for r in train} & {r["root_context_id"] for r in val})
        self.assertEqual((train, val), split_dataset(records, .5, 42))
        self.assertEqual(len(records), 12)

    def test_legacy_context_records_stay_together(self):
        records = [{"context_id": "same"}, {"context_id": "same"}, {"context_id": "other"}]
        train, val = split_dataset(records, .5, 42)
        self.assertFalse({r["context_id"] for r in train} & {r["context_id"] for r in val})

    def test_jsonl_roundtrip_and_filter(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "runs.jsonl"
            write_jsonl([{"messages": [{"content": "中文"}], "outcome": {"auto_reward": 1}},
                         {"outcome": {"auto_reward": None}},
                         {"outcome": {"auto_reward": -1, "exclude": True}}], str(path))
            records = load_dataset(str(path))
            self.assertEqual(len(records), 1)
            self.assertEqual(records[0]["messages"][0]["content"], "中文")
            path.write_text('{bad json}\n')
            with self.assertRaisesRegex(ValueError, r"runs.jsonl:1"):
                load_dataset(str(path))


if __name__ == "__main__":
    unittest.main()
