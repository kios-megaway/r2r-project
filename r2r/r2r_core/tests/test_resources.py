"""Resource contracts, concurrent ownership, failure cleanup and real primitive use."""
import concurrent.futures
import hashlib
import json
import sys
import tempfile
import threading
import unittest
import weakref
from pathlib import Path

RUNTIME = Path(__file__).resolve().parents[1] / "python_runtime"
sys.path.insert(0, str(RUNTIME))
from r2r.resources import (
    ResourceSpec, ResourceManager, ResourceLoader, ResourceResolver, ResolvedResource,
    ResourceConfigError, ResourceIntegrityError, ResourceLoadError, ResourceCleanupError,
    ResourceBusy, ResourceClosed, ResourceCancelled,
)
from r2r import R2RPrimitiveBase
from primitive_instance_pool import PrimitiveInstance


class CountingLoader(ResourceLoader):
    def __init__(self):
        self.loads = []
        self.unloads = []
        self.entered = threading.Event()
        self.proceed = threading.Event()
        self.proceed.set()
        self.fail = False
        self.fail_unload = False

    def load(self, resource, context):
        self.loads.append(resource.spec.id)
        self.entered.set()
        if not self.proceed.wait(5):
            raise RuntimeError("test loader timed out")
        context.check_cancelled()
        if self.fail:
            raise RuntimeError("load failure")
        return {"id": resource.spec.id, "payload": resource.path.read_bytes() if resource.path and resource.path.is_file() else resource.data}

    def unload(self, value):
        self.unloads.append(value["id"])
        if self.fail_unload:
            raise RuntimeError("unload failure")


class ResourceTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        (self.root / "a.json").write_text('{"weight": 2}')
        (self.root / "b.json").write_text('{"weight": 3}')
        self.loader = CountingLoader()
        self.managers = []

    def tearDown(self):
        for manager in self.managers:
            try:
                manager.close()
            except ResourceCleanupError:
                pass
        self.temp.cleanup()

    def manager(self, **options):
        manager = ResourceManager(self.root, **options)
        manager.register_loader("test", self.loader)
        self.managers.append(manager)
        return manager

    def spec(self, name="a", **overrides):
        data = {"schema_version": "r2r.resource.v1", "id": name, "kind": "mock-model",
                "version": "1", "uri": "package://" + name + ".json", "loader": "test"}
        data.update(overrides)
        return data

    def test_inspect_resolves_identity_without_loading(self):
        manager = self.manager()
        spec = self.spec()
        metadata = manager.inspect(spec)
        self.assertEqual(self.loader.loads, [])
        with manager.acquire(spec) as lease:
            self.assertEqual(metadata, {'fingerprint': lease.fingerprint, 'cache_key': lease.key})
        self.assertEqual(self.loader.loads, ['a'])
        manager.close()
        with self.assertRaises(ResourceClosed):
            manager.inspect(spec)


    def test_immutable_descriptor_and_cache_identity(self):
        data = self.spec(options={"device": {"id": 0}})
        spec = ResourceSpec(data)
        data["options"]["device"]["id"] = 1
        copy = spec.options
        copy["device"]["id"] = 2
        self.assertEqual(spec.options, {"device": {"id": 0}})
        manager = self.manager()
        with manager.acquire(spec) as a, manager.acquire(spec) as b:
            self.assertIs(a.value, b.value)
            self.assertEqual(manager.snapshot()["entries"][0]["refs"], 2)
        self.assertEqual(self.loader.loads, ["a"])
        self.assertEqual(self.loader.unloads, [])
        manager.close()
        self.assertEqual(self.loader.unloads, ["a"])

    def test_lru_never_evicts_pinned_values(self):
        manager = self.manager(max_entries=1)
        a = manager.acquire(self.spec())
        with self.assertRaises(ResourceBusy):
            manager.acquire(self.spec("b"))
        self.assertEqual(self.loader.unloads, [])
        a.close()
        with self.assertRaises(ResourceClosed):
            _ = a.value
        with manager.acquire(self.spec("b")):
            self.assertEqual(self.loader.unloads, ["a"])
        a.close()
        self.assertEqual(manager.clear_idle(), 1)
        self.assertEqual(self.loader.unloads, ["a", "b"])

    def test_closed_lease_does_not_retain_evicted_backend_object(self):
        class Payload:
            pass
        class Loader(ResourceLoader):
            def load(self, resource, context):
                return Payload()
        manager = self.manager(max_entries=1)
        manager.register_loader("payload", Loader())
        old = manager.acquire(self.spec(loader="payload"))
        reference = weakref.ref(old.value)
        old.close()
        with manager.acquire(self.spec("b", loader="payload")):
            pass
        self.assertIsNone(reference())

    def test_lru_prefers_least_recently_used(self):
        manager = self.manager(max_entries=2)
        with manager.acquire(self.spec()): pass
        with manager.acquire(self.spec("b")): pass
        with manager.acquire(self.spec()): pass
        (self.root / "c.json").write_text("3")
        with manager.acquire(self.spec("c")): pass
        self.assertEqual(self.loader.unloads, ["b"])

    def test_budget_has_no_destructive_partial_eviction_on_rejection(self):
        manager = self.manager(max_entries=5, budget=3)
        pinned = manager.acquire(self.spec(cost=2))
        with manager.acquire(self.spec("b", cost=1)): pass
        with self.assertRaises(ResourceBusy):
            manager.acquire(self.spec("b", options={"different": True}, cost=2))
        self.assertEqual(self.loader.unloads, [])
        self.assertEqual(len(manager.snapshot()["entries"]), 2)
        pinned.close()
        with self.assertRaises(ResourceBusy):
            manager.acquire(self.spec(cost=4))

    def test_options_version_and_content_change_identity(self):
        manager = self.manager(max_entries=10)
        keys = []
        for spec in (self.spec(), self.spec(options={"device": "cpu"}), self.spec(version="2")):
            with manager.acquire(spec) as lease:
                keys.append(lease.key)
        (self.root / "a.json").write_text('{"weight": 4}')
        with manager.acquire(self.spec()) as lease:
            keys.append(lease.key)
        self.assertEqual(len(set(keys)), 4)

    def test_package_boundary_and_missing_sources(self):
        manager = self.manager()
        outside = self.root.parent / "outside-resource"
        (self.root / "link").symlink_to(outside)
        for uri in ("package://../outside-resource", "package://link", "file://remote/a",
                    "package:///a.json", "file:relative", "package://a.json?x=1",
                    "package://%2e%2e/a", "package://a.json#fragment"):
            with self.subTest(uri=uri), self.assertRaises(ResourceConfigError):
                manager.acquire(self.spec(uri=uri))
        with self.assertRaises(ResourceConfigError):
            manager.acquire(self.spec(uri="package://missing"))
        with manager.acquire(self.spec(uri=(self.root / "a.json").as_uri())) as lease:
            self.assertIn(b"weight", lease.value["payload"])

    def test_hash_and_directory_manifest(self):
        manager = self.manager()
        digest = hashlib.sha256((self.root / "a.json").read_bytes()).hexdigest()
        with manager.acquire(self.spec(sha256=digest.upper())) as lease:
            self.assertEqual(lease.fingerprint, digest)
        with self.assertRaises(ResourceIntegrityError):
            manager.acquire(self.spec(sha256="0" * 64))
        directory = self.root / "bundle"
        directory.mkdir()
        (directory / "weights").write_bytes(b"abc")
        manifest = {"weights": hashlib.sha256(b"abc").hexdigest()}
        with manager.acquire(self.spec(uri="package://bundle", files=manifest)) as lease:
            old = lease.fingerprint
        (directory / "config").write_text("{}")
        with manager.acquire(self.spec(uri="package://bundle", files=manifest)) as lease:
            self.assertNotEqual(old, lease.fingerprint)
        with self.assertRaises(ResourceIntegrityError):
            manager.acquire(self.spec(uri="package://bundle", files={"missing": "0" * 64}))
        (directory / "symlink").symlink_to(self.root / "a.json")
        with self.assertRaises(ResourceConfigError):
            manager.acquire(self.spec(uri="package://bundle"))

    def test_json_bytes_and_unknown_plugins(self):
        manager = self.manager()
        with manager.acquire(self.spec(loader="json")) as lease:
            self.assertEqual(lease.value, {"weight": 2})
        with manager.acquire(self.spec(loader="bytes")) as lease:
            self.assertIsInstance(lease.value, bytes)
        for override in ({"loader": "missing"}, {"uri": "custom://x"}):
            with self.assertRaises(ResourceConfigError):
                manager.acquire(self.spec(**override))
        with self.assertRaises(ResourceConfigError):
            manager.register_loader("test", self.loader)
        (self.root / "a.json").write_text("not-json")
        with self.assertRaises(ResourceLoadError):
            manager.acquire(self.spec(loader="json"))

    def test_arbitrary_service_and_device_resolver(self):
        class Resolver(ResourceResolver):
            def resolve(self, spec, context):
                return ResolvedResource(spec, "device-serial-123-revision-2", data={"serial": 123})
        manager = self.manager()
        manager.register_resolver("device", Resolver())
        with manager.acquire(self.spec(uri="device://camera/123", kind="camera")) as lease:
            self.assertEqual(lease.value["payload"], {"serial": 123})

    def test_close_defers_pinned_cleanup(self):
        manager = self.manager()
        a = manager.acquire(self.spec())
        manager.close()
        self.assertEqual(self.loader.unloads, [])
        self.assertEqual(a.value["id"], "a")
        with self.assertRaises(ResourceClosed):
            manager.acquire(self.spec())
        a.close()
        self.assertEqual(self.loader.unloads, ["a"])
        manager.close()
        self.assertEqual(self.loader.unloads, ["a"])

    def test_failed_load_leaves_no_entry_and_can_retry(self):
        manager = self.manager()
        self.loader.fail = True
        with self.assertRaises(ResourceLoadError):
            manager.acquire(self.spec())
        self.assertEqual(manager.snapshot()["entries"], [])
        self.loader.fail = False
        with manager.acquire(self.spec()): pass
        self.assertEqual(self.loader.loads, ["a", "a"])

    def test_cleanup_failure_blocks_new_admission(self):
        manager = self.manager(max_entries=1)
        with manager.acquire(self.spec()): pass
        self.loader.fail_unload = True
        with self.assertRaises(ResourceCleanupError):
            manager.acquire(self.spec("b"))
        self.assertTrue(manager.snapshot()["unload_failed"])
        with self.assertRaises(ResourceCleanupError):
            manager.acquire(self.spec())
        self.assertEqual(self.loader.loads, ["a"])

    def test_cancelled_load_cleans_successfully_returned_value(self):
        cancelled = [False]
        manager = self.manager(cancelled=lambda: cancelled[0])
        original = self.loader.load
        def load(resource, context):
            value = original(resource, context)
            cancelled[0] = True
            return value
        self.loader.load = load
        with self.assertRaises(ResourceCancelled):
            manager.acquire(self.spec())
        self.assertEqual(self.loader.unloads, ["a"])
        self.assertEqual(manager.snapshot()["entries"], [])

    def test_source_mutation_during_load_discards_value(self):
        manager = self.manager()
        original = self.loader.load
        def load(resource, context):
            value = original(resource, context)
            resource.path.write_text('{"weight":99}')
            return value
        self.loader.load = load
        with self.assertRaises(ResourceIntegrityError):
            manager.acquire(self.spec())
        self.assertEqual(self.loader.unloads, ["a"])

    def test_concurrent_acquires_load_once(self):
        manager = self.manager()
        self.loader.proceed.clear()
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            futures = [pool.submit(manager.acquire, self.spec()) for _ in range(8)]
            self.assertTrue(self.loader.entered.wait(2))
            self.loader.proceed.set()
            leases = [future.result(5) for future in futures]
        self.assertEqual(self.loader.loads, ["a"])
        self.assertTrue(all(lease.value is leases[0].value for lease in leases))
        for lease in leases: lease.close()

    def test_close_during_load_disposes_value(self):
        manager = self.manager()
        self.loader.proceed.clear()
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(manager.acquire, self.spec())
            self.assertTrue(self.loader.entered.wait(2))
            manager.close()
            self.loader.proceed.set()
            with self.assertRaises(ResourceClosed):
                future.result(5)
        self.assertEqual(self.loader.unloads, ["a"])

    def test_recursive_load_fails_instead_of_deadlocking(self):
        manager = self.manager()
        self.loader.load = lambda resource, context: manager.acquire(self.spec("b"))
        with self.assertRaisesRegex(ResourceConfigError, "recursively"):
            manager.acquire(self.spec())

    def test_descriptor_contract_rejects_invalid_fields(self):
        for override in ({"schema_version": "v2"}, {"extra": 1}, {"loader": "x:y"},
                         {"cost": True}, {"cost": -1}, {"options": []},
                         {"options": {"a": float("nan")}}, {"sha256": "bad"},
                         {"files": {"../escape": "0" * 64}}, {"uri": "relative"},
                         {"kind": "model\n"}, {"id": ""}):
            with self.subTest(override=override), self.assertRaises(ResourceConfigError):
                ResourceSpec(self.spec(**override))

    def test_worker_closes_resources_even_if_user_cleanup_raises(self):
        root = self.root
        loader = self.loader
        class Primitive(R2RPrimitiveBase):
            def init(self, config):
                self.resources = self.create_resource_manager(cancelled=lambda: False)
                self.resources.context = type(self.resources.context)(root)
                self.resources.register_loader("test", loader)
                with self.resources.acquire(config): pass
            def cleanup(self):
                raise RuntimeError("user cleanup failed")
        instance = PrimitiveInstance("Review.Resources", Primitive)
        instance.init(self.spec())
        instance.cleanup()
        self.assertEqual(loader.unloads, ["a"])

    def test_worker_cleans_resources_after_partial_init_failure(self):
        root = self.root
        loader = self.loader
        class Primitive(R2RPrimitiveBase):
            def init(self, config):
                self.resources = self.create_resource_manager(cancelled=lambda: False)
                self.resources.context = type(self.resources.context)(root)
                self.resources.register_loader("test", loader)
                with self.resources.acquire(config): pass
                raise RuntimeError("initialization failed")
        instance = PrimitiveInstance("Review.Resources", Primitive)
        with self.assertRaises(RuntimeError):
            instance.init(self.spec())
        self.assertEqual(loader.unloads, ["a"])

    def test_bundle_descriptor_is_reusable_from_unrelated_primitive_roots(self):
        descriptor = self.root / "resource.json"
        descriptor.write_text(json.dumps(self.spec(uri="bundle://a.json", loader="json")))
        spec = ResourceSpec.from_file(descriptor)
        self.assertEqual(spec.uri, (self.root / "a.json").as_uri())
        with ResourceManager(self.root / "primitive-a") as first, ResourceManager(self.root / "primitive-b") as second:
            with first.acquire(spec) as a, second.acquire(ResourceSpec.from_file(descriptor)) as b:
                self.assertEqual(a.value, {"weight": 2})
                self.assertEqual(a.fingerprint, b.fingerprint)
                self.assertEqual(a.key, b.key)

    def test_bundle_descriptor_relocates_and_percent_encodes_paths(self):
        import shutil
        (self.root / "payload #%.json").write_text('{"id":7}')
        descriptor = self.root / "resource.json"
        descriptor.write_text(json.dumps(self.spec(uri="bundle://payload%20%23%25.json", loader="json")))
        moved = self.root / "moved"
        moved.mkdir()
        shutil.copyfile(self.root / "payload #%.json", moved / "payload #%.json")
        shutil.copyfile(descriptor, moved / "resource.json")
        spec = ResourceSpec.from_file(moved / "resource.json")
        with ResourceManager(self.root / "unrelated") as manager, manager.acquire(spec) as lease:
            self.assertEqual(lease.value, {"id": 7})
            self.assertEqual(spec.uri, (moved / "payload #%.json").as_uri())

    def test_bundle_descriptor_rejects_escape_and_keeps_package_uri_semantics(self):
        descriptor = self.root / "resource.json"
        outside = self.root.parent / "outside-bundle"
        (self.root / "escape").symlink_to(outside)
        for uri in ("bundle://../outside", "bundle:///absolute", "bundle://%2e%2e/outside",
                    "bundle://escape", "bundle://a.json?x=1", "bundle://a.json#x", "bundle:relative"):
            with self.subTest(uri=uri):
                descriptor.write_text(json.dumps(self.spec(uri=uri)))
                with self.assertRaises(ResourceConfigError):
                    ResourceSpec.from_file(descriptor)
        descriptor.write_text(json.dumps(self.spec(uri="package://assets/config.json")))
        self.assertEqual(ResourceSpec.from_file(descriptor).uri, "package://assets/config.json")

    def test_shared_descriptor_contract(self):
        cases = json.loads(Path(__file__).with_name("resource_contract.json").read_text())
        for item in cases:
            with self.subTest(name=item["name"]):
                if item["valid"]:
                    ResourceSpec(item["document"])
                else:
                    with self.assertRaises(ResourceConfigError):
                        ResourceSpec(item["document"])

    def test_standalone_sdk_module_matches_runtime(self):
        sdk = RUNTIME.parents[1] / "python_sdk/r2r/resources.py"
        self.assertEqual(sdk.read_bytes(), (RUNTIME / "r2r/resources.py").read_bytes())


if __name__ == "__main__":
    unittest.main()
