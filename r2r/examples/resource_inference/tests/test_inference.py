"""Real example execution through the Worker instance lifecycle, without GPU."""
import sys
import unittest
from pathlib import Path
ROOT = Path(__file__).resolve().parents[3]
sys.path[:0] = [str(ROOT / "r2r_core/python_runtime"), str(Path(__file__).resolve().parents[1] / "primitives/python")]
from primitive_instance_pool import PrimitiveInstancePool
from r2r.resources import ResourceConfigError
ID = "R2R.Example.ResourceInference__demo"


class InferenceTests(unittest.TestCase):
    def setUp(self):
        self.pool = PrimitiveInstancePool()
    def tearDown(self):
        self.pool.cleanup_all()
    def run_model(self, model, *, budget=5, episode="test-episode"):
        instance = self.pool.get_or_create(ID, {"max_entries": 3, "budget": budget})
        result = instance.execute({"model": model, "episode_id": episode, "feature": 0.4})
        self.assertTrue(result["success"])
        return result["data"]["inference"]
    def test_switching_reuses_models_and_keeps_request_identity(self):
        a = self.run_model("general")
        b = self.run_model("precision")
        again = self.run_model("general", episode="next-episode")
        self.assertEqual(a["load_id"], again["load_id"])
        self.assertNotEqual(a["load_id"], b["load_id"])
        self.assertEqual(again["loads"], 2)
        self.assertEqual(again["unloads"], 0)
        self.assertAlmostEqual(a["action"], 0.41)
        self.assertAlmostEqual(b["action"], 0.11)
        self.assertEqual(again["episode_id"], "next-episode")
    def test_budget_evicts_old_model_and_reloads_on_return(self):
        a = self.run_model("general", budget=3)
        self.run_model("precision", budget=3)
        again = self.run_model("general", budget=3)
        self.assertNotEqual(a["load_id"], again["load_id"])
        self.assertEqual(again["loads"], 3)
        self.assertEqual(again["unloads"], 2)
    def test_invalid_selection_does_not_replace_loaded_model(self):
        a = self.run_model("general")
        instance = self.pool.get_or_create(ID)
        with self.assertRaises(ResourceConfigError):
            instance.execute({"model": "missing", "episode_id": "x"})
        again = self.run_model("general")
        self.assertEqual(a["load_id"], again["load_id"])
    def test_worker_cleanup_unloads_all_models(self):
        self.run_model("general")
        self.run_model("precision")
        loader = self.pool.get_or_create(ID).instance.policy_loader
        self.pool.cleanup_all()
        self.assertEqual(loader.unloads, 2)


if __name__ == "__main__":
    unittest.main()
