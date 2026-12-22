"""Parameter Accessor Module Test"""

import unittest
import sys
import os
import json

# Add SDK Path
sdk_path = os.path.join(os.path.dirname(__file__), '../python_sdk')
if os.path.exists(sdk_path):
    sys.path.insert(0, sdk_path)

from r2r.params_accessor import ParamsAccessor


class MockPrimitive:
    """Simulate the original object"""
    def __init__(self):
        pass


class TestParamsAccessor(unittest.TestCase):
    """Test Parameter Accessor"""

    def setUp(self):
        self.primitive = MockPrimitive()

    def test_basic_access(self):
        """Test Basic Access"""
        params_json = json.dumps({
            "width": 640,
            "height": 480,
            "threshold": 0.5,
            "name": "test"
        })

        accessor = ParamsAccessor(self.primitive, params_json)

        # Use [] access
        self.assertEqual(accessor["width"], 640)
        self.assertEqual(accessor["height"], 480)
        self.assertEqual(accessor["threshold"], 0.5)
        self.assertEqual(accessor["name"], "test")

    def test_get_with_default(self):
        """Test access with default values"""
        params_json = json.dumps({
            "width": 640
        })

        accessor = ParamsAccessor(self.primitive, params_json)

        # Existing parameters
        self.assertEqual(accessor.get("width"), 640)

        # _Other Organiser
        self.assertEqual(accessor.get("height", 480), 480)
        self.assertIsNone(accessor.get("missing"))

    def test_key_error(self):
        """Test non-existent keys"""
        params_json = json.dumps({
            "width": 640
        })

        accessor = ParamsAccessor(self.primitive, params_json)

        # The key to access does not exist should be thrown out of KeyError
        with self.assertRaises(KeyError):
            _ = accessor["missing_key"]

    def test_contains(self):
        """Tests include checks"""
        params_json = json.dumps({
            "width": 640,
            "height": 480
        })

        accessor = ParamsAccessor(self.primitive, params_json)

        self.assertIn("width", accessor)
        self.assertIn("height", accessor)
        self.assertNotIn("missing", accessor)

    def test_keys_values_items(self):
        """Testing the keys/values/items method"""
        params_json = json.dumps({
            "width": 640,
            "height": 480,
            "name": "test"
        })

        accessor = ParamsAccessor(self.primitive, params_json)

        # Test keys.
        keys = list(accessor.keys())
        self.assertEqual(len(keys), 3)
        self.assertIn("width", keys)
        self.assertIn("height", keys)
        self.assertIn("name", keys)

        # Test values.
        values = list(accessor.values())
        self.assertEqual(len(values), 3)
        self.assertIn(640, values)
        self.assertIn(480, values)
        self.assertIn("test", values)

        # Test items.
        items = list(accessor.items())
        self.assertEqual(len(items), 3)
        self.assertIn(("width", 640), items)
        self.assertIn(("height", 480), items)

    def test_to_dict(self):
        """Test to convert to dictionary"""
        params_json = json.dumps({
            "width": 640,
            "height": 480
        })

        accessor = ParamsAccessor(self.primitive, params_json)
        result = accessor.to_dict()

        self.assertEqual(result["width"], 640)
        self.assertEqual(result["height"], 480)

        # A copy should be returned without prejudice to the original
        result["width"] = 1024
        self.assertEqual(accessor["width"], 640)

    def test_empty_params(self):
        """Test empty parameters"""
        accessor = ParamsAccessor(self.primitive, "")

        self.assertEqual(accessor.to_dict(), {})
        self.assertEqual(accessor.get("any", "default"), "default")

    def test_invalid_json(self):
        """Test invalid JSON"""
        accessor = ParamsAccessor(self.primitive, "invalid json {")

        # It should be downgraded to an empty dictionary, without dropping out anomalies.
        self.assertEqual(accessor.to_dict(), {})

    def test_nested_params(self):
        """Test nesting parameters"""
        params_json = json.dumps({
            "model": {
                "name": "yolov8",
                "version": "1.0"
            },
            "threshold": 0.5
        })

        accessor = ParamsAccessor(self.primitive, params_json)

        # Access embedded objects
        model = accessor["model"]
        self.assertIsInstance(model, dict)
        self.assertEqual(model["name"], "yolov8")
        self.assertEqual(model["version"], "1.0")

    def test_array_params(self):
        """Test array parameters"""
        params_json = json.dumps({
            "classes": ["person", "car", "dog"],
            "thresholds": [0.5, 0.6, 0.7]
        })

        accessor = ParamsAccessor(self.primitive, params_json)

        classes = accessor["classes"]
        self.assertIsInstance(classes, list)
        self.assertEqual(len(classes), 3)
        self.assertEqual(classes[0], "person")

        thresholds = accessor["thresholds"]
        self.assertEqual(len(thresholds), 3)
        self.assertAlmostEqual(thresholds[0], 0.5)

    def test_type_preservation(self):
        """Test type maintained"""
        params_json = json.dumps({
            "int_val": 42,
            "float_val": 3.14,
            "bool_val": True,
            "str_val": "hello",
            "null_val": None
        })

        accessor = ParamsAccessor(self.primitive, params_json)

        self.assertIsInstance(accessor["int_val"], int)
        self.assertIsInstance(accessor["float_val"], float)
        self.assertIsInstance(accessor["bool_val"], bool)
        self.assertIsInstance(accessor["str_val"], str)
        self.assertIsNone(accessor["null_val"])


class TestParamsWithDefaultValues(unittest.TestCase):
    """Default processing of test parameters"""

    def test_spec_defaults(self):
        """Test the default value defined in spec"""
        # Simulation of spec definitions
        spec_args = [
            {"name": "threshold", "type": "float", "default": 0.5},
            {"name": "max_items", "type": "int", "default": 10},
            {"name": "model", "type": "string", "default": "yolov8"}
        ]

        # Only partial parameters are provided by users
        params_json = json.dumps({
            "threshold": 0.8
        })

        accessor = ParamsAccessor(MockPrimitive(), params_json)

        # Parameters provided
        self.assertEqual(accessor["threshold"], 0.8)

        # Parameters not provided should use get() with default values
        # (Note: Actual defaults should be dealt with in the primitive logic, here is only a demonstration)
        self.assertEqual(accessor.get("max_items", 10), 10)
        self.assertEqual(accessor.get("model", "yolov8"), "yolov8")


if __name__ == '__main__':
    unittest.main()
