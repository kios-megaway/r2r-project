"""Validation module testing while data formats are running"""

import unittest
import sys
import os
import json

# Add SDK Path
sdk_path = os.path.join(os.path.dirname(__file__), '../python_sdk')
if os.path.exists(sdk_path):
    sys.path.insert(0, sdk_path)
else:
    sdk_path = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', 'python_sdk'))
    if os.path.exists(sdk_path):
        sys.path.insert(0, sdk_path)

from r2r.types import (
    TYPE_REGISTRY,
    validate_payload,
    PASSTHROUGH_TYPES,
    Custom,
    Image,
    JointState,
    register_type,
    DataType,
)


class TestCustomType(unittest.TestCase):
    """Test Custom Passage Type"""

    def test_registered(self):
        """Custom has been registered in the global registration form"""
        self.assertIn("Custom", TYPE_REGISTRY)

    def test_roundtrip_dict(self):
        """dict Content Aligns"""
        c = Custom(data={"a": 1, "b": [2, 3]})
        c2 = Custom.from_dict(c.to_dict())
        self.assertEqual(c2.data, {"a": 1, "b": [2, 3]})

    def test_roundtrip_arbitrary(self):
        """Any content as it is passed"""
        for payload in ["str", 42, [1, 2], None, {"nested": {"x": 1}}]:
            c = Custom(data=payload)
            self.assertEqual(Custom.from_dict(c.to_dict()).data, payload)


class TestValidatePassthrough(unittest.TestCase):
    """Passage type: always released, no structure verified"""

    def test_passthrough_types_pass_anything(self):
        for t in ["", "string", "bytes", "JSON", "Custom", "any"]:
            ok, err = validate_payload(t, b"any raw bytes \x00\x01\x02")
            self.assertTrue(ok, f"type {t!r} should pass, got err={err}")
            self.assertEqual(err, "")

    def test_passthrough_set_contents(self):
        """PASSTHROUGH_TYPES contains at least the agreed type of transtask"""
        for t in ["", "string", "bytes", "JSON", "Custom", "any"]:
            self.assertIn(t, PASSTHROUGH_TYPES)

    def test_unknown_type_passes(self):
        """Unregistered type of release (avoidance of injury due to inconsistent / version)"""
        ok, err = validate_payload("TotallyUnknownType", b"whatever")
        self.assertTrue(ok)
        self.assertEqual(err, "")


class TestValidateRegistered(unittest.TestCase):
    """Registered and non-broadcast type: mandatory verification"""

    def _valid_image_bytes(self):
        img = Image(width=8, height=8, channels=3, encoding="rgb8",
                    data=b"\x00" * (8 * 8 * 3))
        return json.dumps(img.to_dict()).encode("utf-8")

    def test_valid_image_passes(self):
        ok, err = validate_payload("Image", self._valid_image_bytes())
        self.assertTrue(ok, f"valid Image should pass, got err={err}")

    def test_garbage_json_fails_image(self):
        """Unsatisfactory structure (required field missing) should fail"""
        ok, err = validate_payload("Image", b'{"garbage": 1}')
        self.assertFalse(ok)
        self.assertTrue(err)

    def test_non_json_fails(self):
        """Non-JSON byte feeding to binding type failed"""
        ok, err = validate_payload("Image", b"\xff\xfe not json at all")
        self.assertFalse(ok)
        self.assertTrue(err)

    def test_valid_joint_state_passes(self):
        js = JointState(joint_names=["j1", "j2"], positions=[0.1, 0.2])
        payload = json.dumps(js.to_dict()).encode("utf-8")
        ok, err = validate_payload("JointState", payload)
        self.assertTrue(ok, f"valid JointState should pass, got err={err}")

    def test_wrong_type_shape_fails(self):
        """Feeding Image's payload to Jordan State port failed."""
        ok, err = validate_payload("JointState", self._valid_image_bytes())
        self.assertFalse(ok)
        self.assertTrue(err)


class TestUserRegisteredType(unittest.TestCase):
    """User-defined registration type automatically enters the mandatory verification path"""

    def test_custom_registered_type_enforced(self):
        @register_type("MyThermalImage")
        class MyThermalImage(DataType):
            def __init__(self, width, height):
                self.width = width
                self.height = height

            def to_dict(self):
                return {"width": self.width, "height": self.height}

            @classmethod
            def from_dict(cls, data):
                return cls(width=data["width"], height=data["height"])

        # Legal
        ok, err = validate_payload("MyThermalImage",
                                   b'{"width": 640, "height": 480}')
        self.assertTrue(ok, f"valid should pass, got err={err}")

        # Missing Fields
        ok, err = validate_payload("MyThermalImage", b'{"width": 640}')
        self.assertFalse(ok)
        self.assertTrue(err)


if __name__ == '__main__':
    unittest.main()
