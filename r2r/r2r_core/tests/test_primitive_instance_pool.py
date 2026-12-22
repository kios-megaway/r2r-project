"""Resource identity and cleanup regressions without models or a Worker process."""
import copy
import sys
import types
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "python_runtime"))
from primitive_instance_pool import PrimitiveInstancePool


class InstancePoolTests(unittest.TestCase):
    def setUp(self):
        self.events = []
        events = self.events

        class Resource:
            def init(self, config):
                self.config = copy.deepcopy(config)
                self.healthy = True
                events.append(("init", copy.deepcopy(config)))
                if config.get("fail"):
                    raise RuntimeError("load failed")
                config["changed_by_resource"] = True

            def health_check(self):
                return self.healthy

            def cleanup(self):
                events.append(("cleanup", self.config))

        module = types.ModuleType("Review_Resource")
        module.UserPrimitive = Resource
        self.modules = patch.dict(sys.modules, {"Review_Resource": module})
        self.modules.start()
        self.pool = PrimitiveInstancePool()

    def tearDown(self):
        self.pool.cleanup_all()
        self.modules.stop()

    def test_same_configuration_reuses_resource(self):
        a = self.pool.get_or_create("Review.Resource", {"weights": "A"})
        b = self.pool.get_or_create("Review.Resource", {"weights": "A"})
        self.assertIs(a, b)
        self.assertEqual(len(self.events), 1)

    def test_changed_configuration_cleans_old_resource_before_loading(self):
        a = self.pool.get_or_create("Review.Resource", {"weights": "A"})
        b = self.pool.get_or_create("Review.Resource", {"weights": "B"})
        self.assertIsNot(a, b)
        self.assertEqual([e[0] for e in self.events], ["init", "cleanup", "init"])
        self.assertEqual(b.metadata.init_config, {"weights": "B"})

    def test_omitted_configuration_preserves_preloaded_resource(self):
        a = self.pool.get_or_create("Review.Resource", {"weights": "A"})
        self.assertIs(self.pool.get_or_create("Review.Resource"), a)
        # An explicit empty object is a request to switch to default configuration.
        self.assertIsNot(self.pool.get_or_create("Review.Resource", {}), a)

    def test_configuration_snapshot_is_not_mutated_by_caller_or_resource(self):
        config = {"weights": {"version": "A"}}
        a = self.pool.get_or_create("Review.Resource", config)
        config["weights"]["version"] = "B"
        self.assertEqual(a.metadata.init_config, {"weights": {"version": "A"}})
        b = self.pool.get_or_create("Review.Resource", config)
        self.assertIsNot(a, b)
        self.assertNotIn("changed_by_resource", b.metadata.init_config)

    def test_force_reinit_cleans_existing_resource(self):
        a = self.pool.get_or_create("Review.Resource", {"weights": "A"})
        b = self.pool.get_or_create("Review.Resource", {"weights": "A"}, force_reinit=True)
        self.assertIsNot(a, b)
        self.assertEqual([e[0] for e in self.events], ["init", "cleanup", "init"])

    def test_failed_reconfiguration_does_not_leave_old_or_partial_resource(self):
        self.pool.get_or_create("Review.Resource", {"weights": "A"})
        with self.assertRaisesRegex(RuntimeError, "load failed"):
            self.pool.get_or_create("Review.Resource", {"fail": True})
        self.assertFalse(self.pool.has_instance("Review.Resource"))
        self.assertEqual([e[0] for e in self.events], ["init", "cleanup", "init", "cleanup"])
        self.assertTrue(self.pool.get_or_create("Review.Resource", {"weights": "C"}).metadata.initialized)

    def test_unhealthy_resource_is_recreated(self):
        a = self.pool.get_or_create("Review.Resource", {"weights": "A"})
        a.instance.healthy = False
        self.assertIsNot(a, self.pool.get_or_create("Review.Resource", {"weights": "A"}))


if __name__ == "__main__":
    unittest.main()
