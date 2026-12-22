import importlib.util
import unittest
from pathlib import Path

PACKAGE = Path(__file__).resolve().parents[1] / "primitives/python/R2R_Perception_Inference"
spec = importlib.util.spec_from_file_location("inference_simulator", PACKAGE / "simulator.py")
simulator = importlib.util.module_from_spec(spec)
spec.loader.exec_module(simulator)


class InferenceSimulatorTests(unittest.TestCase):
    def setUp(self):
        self.algorithms = [
            {"id": "vibration", "description": "vibration", "version": "1",
             "input_format": "r2r.features.v1", "output_format": "r2r.anomaly.v1",
             "weights_asset": "assets/vibration_mock_weights.json"},
            {"id": "temperature", "description": "temperature", "version": "1",
             "input_format": "r2r.features.v1", "output_format": "r2r.anomaly.v1",
             "weights_asset": "assets/temperature_mock_weights.json"},
            {"id": "pressure", "description": "pressure", "version": "1",
             "input_format": "r2r.features.v1", "output_format": "r2r.anomaly.v1",
             "weights_asset": "assets/pressure_mock_weights.json"},
        ]
        self.engine = simulator.InferenceEngine(PACKAGE, self.algorithms, delay_ms=0)

    def tearDown(self):
        self.engine.close()

    def test_all_models_loaded_once_and_selected_models_reused(self):
        load_id = self.engine.load_id
        payload = {"action": "infer", "algorithm_ids": ["vibration", "temperature"],
                   "observation": {"schema_version": "r2r.features.v1", "features": {
                       "vibration_rms": 4.2, "temperature_c": 79.0, "pressure_bar": 5.1}},
                   "metadata": {"site_id": "P-042"}}
        first = self.engine.invoke(payload)
        second = self.engine.invoke(payload)
        self.assertEqual(first["algorithm_count"], 2)
        self.assertEqual(first["anomaly_count"], 2)
        self.assertEqual(first["results"], second["results"])
        self.assertEqual(first["runtime"]["load_id"], load_id)
        self.assertEqual(first["runtime"]["load_count"], 1)
        self.assertEqual(self.engine.models["vibration"]["inference_count"], 2)
        self.assertEqual(self.engine.models["pressure"]["inference_count"], 0)

    def test_list_algorithms_does_not_run_inference(self):
        result = self.engine.invoke({"action": "list_algorithms"})
        self.assertEqual(len(result["algorithms"]), 3)
        self.assertTrue(all(item["simulated"] for item in result["algorithms"]))
        self.assertEqual(self.engine.models["vibration"]["inference_count"], 0)

    def test_unknown_algorithm_rejected_before_partial_execution(self):
        with self.assertRaises(simulator.InferenceInputError):
            self.engine.invoke({"algorithm_ids": ["vibration", "missing"],
                                "observation": {"schema_version": "r2r.features.v1",
                                                "features": {"vibration_rms": 3}}})
        self.assertEqual(self.engine.models["vibration"]["inference_count"], 0)

    def test_missing_feature_rejected_before_partial_execution(self):
        with self.assertRaises(simulator.InferenceInputError):
            self.engine.invoke({"algorithm_ids": ["vibration", "temperature"],
                                "observation": {"schema_version": "r2r.features.v1",
                                                "features": {"vibration_rms": 3}}})
        self.assertEqual(self.engine.models["vibration"]["inference_count"], 0)

    def test_config_rejects_asset_path_traversal_and_duplicate_ids(self):
        malicious = [dict(self.algorithms[0], weights_asset="../../secret.json")]
        with self.assertRaises(simulator.InferenceConfigError):
            simulator.load_algorithms(PACKAGE, malicious)
        with self.assertRaises(simulator.InferenceConfigError):
            simulator.load_algorithms(PACKAGE, [self.algorithms[0], self.algorithms[0]])

    def test_finite_numeric_inputs_and_selection_validation(self):
        for value in (True, float("nan"), float("inf"), 10**400, "3.0", None):
            with self.subTest(value=type(value).__name__):
                with self.assertRaises(simulator.InferenceInputError):
                    self.engine.invoke({"algorithm_ids": ["vibration"], "observation": {
                        "schema_version": "r2r.features.v1", "features": {"vibration_rms": value}}})
        for ids in ([], ["vibration", "vibration"], [1], "vibration"):
            with self.assertRaises(simulator.InferenceInputError):
                self.engine.invoke({"algorithm_ids": ids})

    def test_metadata_size_and_cooperative_cancellation(self):
        payload = {"algorithm_ids": ["vibration"], "metadata": {"data": "x" * 1025},
                   "observation": {"schema_version": "r2r.features.v1", "features": {"vibration_rms": 3}}}
        with self.assertRaises(simulator.InferenceInputError):
            self.engine.invoke(payload)
        self.engine.cancelled = lambda: True
        with self.assertRaises(simulator.InferenceCancelled):
            self.engine.invoke({"action": "list_algorithms"})

    def test_invalid_delay_and_input_format_rejected_at_initialization(self):
        for delay in (-1, 5001, True, 0.1):
            with self.assertRaises(simulator.InferenceConfigError):
                simulator.InferenceEngine(PACKAGE, self.algorithms, delay_ms=delay)
        with self.assertRaises(simulator.InferenceConfigError):
            simulator.load_algorithms(PACKAGE, [dict(self.algorithms[0], input_format="invented")])


if __name__ == "__main__":
    unittest.main()
