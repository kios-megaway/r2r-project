import unittest
from r2r.testing import PrimitiveTest, invoke
from R2R_Acme_DrinkOrder import UserPrimitive


class DrinkOrderTests(unittest.TestCase):
    def test_default_quantity(self):
        with PrimitiveTest(UserPrimitive) as service:
            result = service.call({"beverage": "water"})
            self.assertTrue(result["success"])
            self.assertEqual(result["data"]["receipt"]["quantity"], 1)
            self.assertEqual(result["data"]["receipt"]["state"], "MOCK_ACCEPTED")

    def test_explicit_quantity_and_instance_reuse(self):
        with PrimitiveTest(UserPrimitive) as service:
            first = service.call({"beverage": "coffee", "quantity": 2})
            second = service.call({"beverage": "water"})
            self.assertEqual(first["data"]["receipt"]["quantity"], 2)
            self.assertEqual(first["data"]["receipt"]["load_id"], second["data"]["receipt"]["load_id"])
            self.assertNotEqual(first["data"]["receipt"]["order_id"], second["data"]["receipt"]["order_id"])

    def test_invalid_requests(self):
        for request in ({}, {"beverage": "tea"}, {"beverage": "water", "quantity": 0},
                        {"beverage": "water", "quantity": 4}, {"beverage": "water", "quantity": True},
                        {"beverage": "water", "quantity": "2"}, {"beverage": "water", "slots": {}}):
            with self.subTest(request=request):
                with PrimitiveTest(UserPrimitive) as service:
                    with self.assertRaises(ValueError):
                        service.call(request)

    def test_cancelled(self):
        with PrimitiveTest(UserPrimitive, cancelled=lambda: True) as service:
            result = service.call({"beverage": "water"})
            self.assertFalse(result["success"])

    def test_ordinary_finite_call(self):
        result = invoke(UserPrimitive, {"beverage": "coffee", "quantity": 2})
        self.assertTrue(result["success"])
        self.assertEqual(result["data"]["receipt"]["beverage"], "coffee")


if __name__ == "__main__":
    unittest.main(verbosity=2)
