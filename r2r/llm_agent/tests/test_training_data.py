import copy
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from agent_loop import RunResult
from training_data import (annotation_templates, build_sft_samples, digest, index_records,
                           latest_annotations, validate_record)
from export_dataset import split_dataset, write_jsonl
from tool_schema import build_tools

SPEC = {"id": "Test.Marker", "spec_declared": True, "args": []}
TOOLS = build_tools([SPEC])


def assistant(mid, call_id, *, label="good", arguments=None):
    return {"role": "assistant", "message_id": mid, "content": None, "tool_calls": [{
        "type": "function", "id": call_id, "function": {"name": "submit_plan", "arguments":
        arguments if arguments is not None else json.dumps({"steps": [{"step_id": "s", "action": "Test.Marker",
                                                                      "params": {"label": label}}]})}}]}


def result(mid, call_id, status, sid=None, validated=True):
    return {"role": "tool", "message_id": mid, "tool_call_id": call_id,
            "content": json.dumps({"status": status, "validated": validated, "dispatched": validated,
                                   "session_id": sid, "detail": "future observation", "issues": ["fix plan"]})}


def record(context="c1", root="c1", parent="", messages=None, decisions=None, status="COMPLETED"):
    if messages is None:
        messages = [{"role": "system", "content": "planner", "message_id": "sys"},
                    {"role": "user", "content": "goal", "message_id": "goal"},
                    assistant("a1", "call1"), result("t1", "call1", status, "s1")]
    return RunResult(context_id=context, root_context_id=root, parent_context_id=parent, session_id="s1",
                     messages=messages, outcome={"status": status, "first_error_class": "PRIMITIVE_ERROR"},
                     tools=copy.deepcopy(TOOLS), capabilities=[SPEC], model_info={"id": "model", "revision": "r1"},
                     decision_message_ids=decisions or ["a1"]).to_transcript()


def replan_records():
    first = record(status="FAILED")
    messages = copy.deepcopy(first["messages"]) + [
        {"role": "user", "message_id": "retry", "content": "repair after failure"},
        assistant("a2", "call2"), result("t2", "call2", "COMPLETED", "s2")]
    second = record(context="c2", parent="c1", messages=messages, decisions=["a2"])
    second["session_id"] = "s2"
    return [first, second]


def approve(annotation):
    annotation.update(review_status="approved", reviewer="reviewer-a", plan_quality="correct", human_reward=1.0)
    return annotation


class TrainingDataTests(unittest.TestCase):
    def test_pending_is_default_and_auto_is_opt_in(self):
        source = record()
        reviews = annotation_templates([source])
        self.assertEqual(reviews[0]["review_status"], "pending")
        self.assertEqual(build_sft_samples([source], []), [])
        self.assertEqual(build_sft_samples([source], reviews, include_auto_completed=True), [])
        rows = build_sft_samples([source], [], include_auto_completed=True)
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0]["metadata"]["provenance"], "auto_completed_unreviewed")

    def test_sft_supervises_one_decision_not_future_result(self):
        source = record()
        original = copy.deepcopy(source)
        review = approve(annotation_templates([source])[0])
        row = build_sft_samples([source], [review])[0]
        self.assertEqual([m["role"] for m in row["prompt"]], ["system", "user"])
        self.assertEqual(len(row["completion"]), 1)
        self.assertNotIn("future observation", json.dumps(row["prompt"] + row["completion"]))
        self.assertTrue(all("message_id" not in m for m in row["prompt"] + row["completion"]))
        self.assertEqual(row["tools"], source["tools"])
        self.assertEqual(row["metadata"]["target_execution"]["status"], "COMPLETED")
        self.assertEqual(source, original)

    def test_replan_keeps_failure_in_prompt_not_completion(self):
        records = replan_records()
        rows = build_sft_samples(records, [], include_auto_completed=True)
        self.assertEqual(len(rows), 1)
        row = rows[0]
        self.assertEqual(row["context_id"], "c2")
        self.assertEqual(row["completion"][0]["tool_calls"][0]["id"], "call2")
        self.assertIn("FAILED", str(row["prompt"]))
        self.assertNotIn("COMPLETED", str(row["prompt"]))
        self.assertEqual(len(annotation_templates(records)), 2)  # no repeated review for historical a1

    def test_invalid_attempt_in_successful_session_is_not_auto_target(self):
        source = record()
        source["messages"][2]["tool_calls"][0]["function"]["arguments"] = "not json"
        source["messages"][3] = result("t1", "call1", "FAILED", validated=False)
        source["messages"] += [assistant("a2", "call2"), result("t2", "call2", "COMPLETED", "s1")]
        source["decision_message_ids"] = ["a1", "a2"]
        rows = build_sft_samples([source], [], include_auto_completed=True)
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0]["metadata"]["target_message_id"], "a2")
        self.assertIn("not json", str(rows[0]["prompt"]))

    def test_corrected_response_is_unverified_and_raw_unchanged(self):
        source = record(status="FAILED")
        original = copy.deepcopy(source)
        review = approve(annotation_templates([source])[0])
        corrected = copy.deepcopy(review["source_response"])
        corrected["tool_calls"][0]["function"]["arguments"]["steps"][0]["params"]["label"] = "human fix"
        review["corrected_response"] = corrected
        row = build_sft_samples([source], [review])[0]
        self.assertIsInstance(row["completion"][0]["tool_calls"][0]["function"]["arguments"], str)
        self.assertIn("human fix", str(row["completion"]))
        self.assertEqual(row["metadata"]["target_execution"],
                         {"status": "UNVERIFIED", "session_id": None, "evidence_message_ids": []})
        self.assertNotIn("outcome", row)
        self.assertEqual(source, original)

    def test_execution_failure_can_be_human_approved_without_claiming_goal_success(self):
        source = record(status="FAILED")
        review = approve(annotation_templates([source])[0])
        review.update(error_category="environment", goal_satisfied=False)
        row = build_sft_samples([source], [review])[0]
        self.assertEqual(row["metadata"]["target_execution"]["status"], "FAILED")
        self.assertFalse(row["metadata"]["source_goal_satisfied"])

    def test_annotation_revisions_and_revocation(self):
        source = record()
        first = approve(annotation_templates([source])[0])
        second = copy.deepcopy(first)
        second.update(annotation_version=2, review_status="rejected", plan_quality="incorrect")
        self.assertEqual(build_sft_samples([source], [second, first], include_auto_completed=True), [])
        conflict = copy.deepcopy(second)
        conflict["notes"] = "conflicting edit"
        with self.assertRaisesRegex(ValueError, "conflicting annotation"):
            latest_annotations([second, conflict], index_records([source]))

    def test_identical_input_duplicates_do_not_duplicate_samples(self):
        source = record()
        review = approve(annotation_templates([source])[0])
        self.assertEqual(len(build_sft_samples([source, copy.deepcopy(source)], [review, copy.deepcopy(review)])), 1)

    def test_annotation_source_digest_prevents_silent_raw_edits(self):
        source = record()
        review = approve(annotation_templates([source])[0])
        source["messages"][1]["content"] = "different goal"
        with self.assertRaisesRegex(ValueError, "source record changed"):
            build_sft_samples([source], [review])

    def test_readonly_preview_not_editable(self):
        source = record()
        review = approve(annotation_templates([source])[0])
        review["source_response"]["content"] = "silently changed"
        with self.assertRaisesRegex(ValueError, "read-only preview"):
            build_sft_samples([source], [review])

    def test_historical_message_cannot_be_claimed_as_new_decision(self):
        records = replan_records()
        reviews = annotation_templates(records)
        reviews[1]["target_message_id"] = "a1"
        with self.assertRaisesRegex(ValueError, "not owned"):
            build_sft_samples(records, reviews)

    def test_tool_snapshot_missing_or_changed_rejected(self):
        source = record()
        source["tools"][0]["function"]["description"] = "changed"
        with self.assertRaisesRegex(ValueError, "snapshot hash"):
            validate_record(source)
        source = record()
        del source["tools"]
        with self.assertRaises(ValueError): validate_record(source)
        source = record()
        del source["schema_version"]
        with self.assertRaisesRegex(ValueError, "legacy traces"):
            validate_record(source)

    def test_tool_result_pairing_rejected(self):
        for modification in ("orphan", "missing", "duplicate"):
            source = record()
            if modification == "orphan": source["messages"][-1]["tool_call_id"] = "other"
            if modification == "missing": source["messages"].pop()
            if modification == "duplicate":
                other = copy.deepcopy(source["messages"][-1]); other["message_id"] = "other"
                source["messages"].append(other)
            with self.subTest(modification=modification), self.assertRaises(ValueError):
                validate_record(source)

    def test_shared_history_cannot_leak_across_roots(self):
        records = replan_records()
        records[1]["root_context_id"] = "another-root"
        with self.assertRaisesRegex(ValueError, "split leakage"):
            index_records(records)

    def test_chain_split_keeps_multiple_decisions_together(self):
        records = replan_records()
        reviews = [approve(r) for r in annotation_templates(records)]
        rows = build_sft_samples(records, reviews)
        train, val = split_dataset(rows, .5, 42)
        self.assertEqual(sorted([len(train), len(val)]), [0, 2])

    def test_bad_approved_review_rejected(self):
        for fields in ({"reviewer": ""}, {"plan_quality": "incorrect"}, {"human_reward": -1},
                       {"human_reward": float("nan")}, {"annotation_version": True},
                       {"target_execution": {"status": "COMPLETED"}}, {"source_context_id": []}):
            source = record(); review = approve(annotation_templates([source])[0]); review.update(fields)
            with self.subTest(fields=fields), self.assertRaises(ValueError):
                build_sft_samples([source], [review])

    def test_malformed_or_unknown_corrected_tool_rejected(self):
        for bad_args, name in (("{", "submit_plan"), ("[]", "submit_plan"), ("{}", "unknown"), ('{"x":NaN}', "submit_plan")):
            source = record(); review = approve(annotation_templates([source])[0])
            corrected = copy.deepcopy(review["source_response"])
            corrected["tool_calls"][0]["function"].update(arguments=bad_args, name=name)
            review["corrected_response"] = corrected
            with self.subTest(arguments=bad_args, name=name), self.assertRaises(ValueError):
                build_sft_samples([source], [review])

    def test_legacy_exclude_blocks_even_approved_or_auto(self):
        source = record(); source["outcome"]["exclude"] = True
        review = approve(annotation_templates([source])[0])
        self.assertEqual(build_sft_samples([source], [review], include_auto_completed=True), [])

    def test_multiple_calls_not_auto_approved(self):
        source = record()
        source["messages"][2]["tool_calls"].append({"type": "function", "id": "nodes",
                                                  "function": {"name": "list_nodes", "arguments": "{}"}})
        source["messages"].append({"role": "tool", "message_id": "nodes-result", "tool_call_id": "nodes",
                                   "content": '{"skipped": true}'})
        self.assertEqual(build_sft_samples([source], [], include_auto_completed=True), [])

    def test_cli_roundtrip_and_no_overwrite(self):
        module_dir = Path(__file__).resolve().parents[1]
        def cli(*args):
            return subprocess.run([sys.executable, *map(str, args)], capture_output=True, text=True)
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp); raw = folder / "raw.jsonl"; annotations = folder / "reviews.jsonl"
            write_jsonl([record()], str(raw)); before = raw.read_bytes()
            command = [module_dir / "annotations.py", "init", raw, "--output", annotations]
            self.assertEqual(cli(*command).returncode, 0)
            self.assertNotEqual(cli(*command).returncode, 0)
            reviews = [approve(json.loads(line)) for line in annotations.read_text().splitlines()]
            write_jsonl(reviews, str(annotations))
            valid = cli(module_dir / "annotations.py", "validate", raw, annotations)
            self.assertEqual(valid.returncode, 0, valid.stderr)
            export = [module_dir / "export_dataset.py", raw, "--format", "sft", "--annotations", annotations,
                      "--val-ratio", "0", "--out-train", folder / "train.jsonl", "--out-val", folder / "val.jsonl"]
            exported = cli(*export)
            self.assertEqual(exported.returncode, 0, exported.stderr)
            row = json.loads((folder / "train.jsonl").read_text())
            self.assertEqual(row["metadata"]["loss_scope"], "completion_only")
            self.assertEqual((folder / "val.jsonl").read_text(), "")
            self.assertNotEqual(cli(*export).returncode, 0)
            self.assertEqual(raw.read_bytes(), before)
            rejected = cli(module_dir / "export_dataset.py", raw, "--out-train", raw, "--out-val", folder / "other")
            self.assertNotEqual(rejected.returncode, 0)
            self.assertEqual(raw.read_bytes(), before)


if __name__ == "__main__":
    unittest.main()
