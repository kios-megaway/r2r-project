"""Actual CLI generation, SDK consumption and relocatable primitive packaging."""
import hashlib
import importlib.util
import json
import os
import pty
import select
import time
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
import yaml

ROOT = Path(__file__).resolve().parents[2]
CLI = Path(os.environ.get("R2R_TEST_CLI", ROOT / "build/bin/r2r_cli"))
BUILD = CLI.parent.parent
sys.path.insert(0, str(ROOT / "r2r_core/python_runtime"))
from r2r.resources import ResourceManager, ResourceSpec, ResourceLoader, ResourceIntegrityError


class BundleLoader(ResourceLoader):
    def load(self, resource, context):
        return (resource.path / "config.json").read_text()


class Terminal:
    def __init__(self, args, cwd, environment):
        self.master, slave = pty.openpty()
        self.log = b""
        self.process = subprocess.Popen([str(CLI), *map(str, args)], cwd=cwd, env=environment,
            stdin=slave, stdout=slave, stderr=slave, start_new_session=True)
        os.close(slave)
    def read_until(self, text, timeout=12):
        target = text.encode();deadline = time.monotonic() + timeout
        while target not in self.log:
            if time.monotonic() > deadline:
                raise AssertionError("PTY timeout: " + text + "\n" + self.log.decode(errors="replace")[-4000:])
            if select.select([self.master], [], [], .1)[0]:
                try: chunk = os.read(self.master, 65536)
                except OSError: chunk = b""
                if not chunk:
                    raise AssertionError("PTY exited: " + self.log.decode(errors="replace")[-4000:])
                self.log += chunk
    def keys(self, keys):
        self.log = b"";os.write(self.master, keys)
    def finish(self):
        deadline = time.monotonic() + 15
        while self.process.poll() is None:
            if time.monotonic() > deadline: raise AssertionError("PTY did not exit")
            if select.select([self.master], [], [], .1)[0]:
                try: self.log += os.read(self.master, 65536)
                except OSError: pass
        return self.process.returncode
    def close(self):
        if self.process.poll() is None:
            self.process.kill();self.process.wait()
        os.close(self.master)


class ResourceScaffoldTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="r2r-resource-scaffold-")
        self.root = Path(self.temporary.name)
        self.environment = dict(os.environ)
        self.environment.pop("PYTHONHOME", None)
        self.environment.update(LD_LIBRARY_PATH=str(BUILD / "lib") + ":" + self.environment.get("LD_LIBRARY_PATH", ""))
    def tearDown(self):
        self.temporary.cleanup()
    def cli(self, *args, ok=True):
        result = subprocess.run([str(CLI), *map(str, args)], cwd=self.root,
            env=self.environment, capture_output=True, text=True, timeout=90)
        self.assertEqual(result.returncode == 0, ok, result.stdout + result.stderr)
        return result
    def descriptor(self, path):
        return json.loads((path / "resource.json").read_text())
    def create_primitive(self, language="python"):
        self.cli("new", "primitive", "R2R.Test.Resource", "--author", "acme", "--package",
                 "--lang", language, "--dir", self.root / "primitives")
        return self.root / "primitives/R2R_Test_Resource__acme"

    def test_resource_wizard_generate_and_cancel(self):
        terminal = Terminal(["new", "resource", "--dir", self.root / "shared"], self.root, self.environment)
        try:
            terminal.read_until("R2R 新建资源包")
            terminal.keys(b"\r")
            terminal.read_until("资源名称")
            terminal.keys(b"shared_config\r")
            terminal.read_until("✓ 可生成")
            terminal.keys(b"s")
            terminal.read_until("资源包已生成")
            terminal.keys(b" ")
            self.assertEqual(terminal.finish(), 0)
        finally: terminal.close()
        descriptor = self.root / "shared/shared_config/1.0.0/resource.json"
        with ResourceManager(self.root / "another-primitive") as manager, manager.acquire(ResourceSpec.from_file(descriptor)) as lease:
            self.assertEqual(lease.value, {})
        terminal = Terminal(["new", "resource", "--dir", self.root / "cancelled"], self.root, self.environment)
        try:
            terminal.read_until("R2R 新建资源包");terminal.keys(b"q")
            self.assertEqual(terminal.finish(), 0)
        finally: terminal.close()
        self.assertFalse((self.root / "cancelled").exists())

    def test_resource_wizard_keeps_invalid_input_on_screen(self):
        terminal = Terminal(["new", "resource", "--dir", self.root / "invalid"], self.root, self.environment)
        try:
            terminal.read_until("R2R 新建资源包");terminal.keys(b"\r")
            terminal.read_until("编辑");terminal.keys(b"bad/name\r")
            terminal.read_until("name must match")
            terminal.keys(b"s");terminal.read_until("name must match")
            terminal.keys(b"q");self.assertEqual(terminal.finish(), 0)
        finally: terminal.close()
        self.assertFalse((self.root / "invalid").exists())

    def test_resource_wizard_switches_to_embedded_mode(self):
        package = self.create_primitive()
        terminal = Terminal(["new", "resource", "config", "--wizard"], self.root, self.environment)
        try:
            terminal.read_until("R2R 新建资源包")
            terminal.keys(b"\x1b[B\r");terminal.read_until("资源保存方式")
            terminal.keys(b"\x1b[C\r");terminal.read_until("原语包目录")
            terminal.keys(b"\x1b[B\r");terminal.read_until("选择原语包目录")
            terminal.keys(b"\r");terminal.read_until("编辑")
            terminal.keys(str(package).encode() + b"\r");terminal.read_until("✓ 可生成")
            terminal.keys(b"s");terminal.read_until("资源包已生成")
            terminal.keys(b" ");self.assertEqual(terminal.finish(), 0)
        finally: terminal.close()
        spec = ResourceSpec.from_file(package / "assets/resources/config/1.0.0/resource.json")
        with ResourceManager(package) as manager, manager.acquire(spec) as lease:
            self.assertEqual(lease.value, {})

    def test_project_resource_menu_and_nested_terminal_restore(self):
        project = self.root / "project"
        self.cli("project", "create", project)
        terminal = Terminal(["project", "edit", project], self.root, self.environment)
        try:
            terminal.read_until("资源包")
            terminal.keys(b"\x1b[B" * 10 + b"\r")
            terminal.read_until("资源包（独立共享 / 嵌入原语）")
            terminal.keys(b"\r");terminal.read_until("R2R 新建资源包")
            terminal.keys(b"\r");terminal.read_until("编辑")
            terminal.keys(b"shared_config\r");terminal.read_until("✓ 可生成")
            terminal.keys(b"s");terminal.read_until("资源包已生成")
            terminal.keys(b" ");terminal.read_until("shared_config@1.0.0")
            terminal.keys(b"\r");terminal.read_until("共享资源引用")
            terminal.keys(b" ");terminal.read_until("资源包（独立共享 / 嵌入原语）")
            terminal.keys(b"q");terminal.read_until("工程目录")
            terminal.keys(b"s");self.assertEqual(terminal.finish(), 0)
        finally: terminal.close()
        self.assertTrue((project / "resources/shared_config/1.0.0/resource.json").is_file())

    def test_wizard_discovers_project_packages_and_shared_root_from_subdirectory(self):
        project = self.root / "project"
        self.cli("project", "create", project)
        self.cli("new", "primitive", "R2R.Test.ProjectResource", "--author", "acme", "--package",
                 "--dir", project / "primitives/python")
        terminal = Terminal(["new", "resource", "embedded", "--wizard"], project / "config", self.environment)
        try:
            terminal.read_until("R2R 新建资源包")
            terminal.keys(b"\x1b[B\r");terminal.read_until("资源保存方式")
            terminal.keys(b"\x1b[C\r");terminal.read_until("原语包目录")
            terminal.keys(b"\x1b[B\r");terminal.read_until("R2R_Test_ProjectResource__acme")
            terminal.keys(b"\r");terminal.read_until("✓ 可生成")
            terminal.keys(b"s");terminal.read_until("资源包已生成")
            terminal.keys(b" ");self.assertEqual(terminal.finish(), 0)
        finally: terminal.close()
        self.assertTrue((project / "primitives/python/R2R_Test_ProjectResource__acme/assets/resources/embedded/1.0.0/resource.json").is_file())
        terminal = Terminal(["new", "resource", "shared", "--wizard"], project / "config", self.environment)
        try:
            terminal.read_until("✓ 可生成")
            terminal.keys(b"s");terminal.read_until("资源包已生成")
            terminal.keys(b" ");self.assertEqual(terminal.finish(), 0)
        finally: terminal.close()
        self.assertTrue((project / "resources/shared/1.0.0/resource.json").is_file())
        self.assertFalse((project / "config/resources").exists())

    def test_shared_resource_survives_project_export_import(self):
        project = self.root / "project"
        self.cli("project", "create", project)
        self.cli("new", "resource", "config", "--dir", project / "resources")
        archive = self.root / "project.tar.gz"
        self.cli("project", "export", project, "-o", archive)
        target = self.root / "imported"
        self.cli("project", "import", archive, "--dir", target)
        spec = ResourceSpec.from_file(target / "resources/config/1.0.0/resource.json")
        with ResourceManager(target / "primitives/python/AnyPrimitive") as manager, manager.acquire(spec) as lease:
            self.assertEqual(lease.value, {})

    def test_two_different_primitive_packages_use_one_shared_resource(self):
        from primitive_instance_pool import PrimitiveInstancePool
        source = self.root / "calibration.json";source.write_text('{"offset":0.25}')
        self.cli("new", "resource", "calibration", "--source", source, "--loader", "json")
        descriptor = self.root / "resources/calibration/1.0.0/resource.json"
        ids = ["R2R.Test.SharedA__acme", "R2R.Test.SharedB__acme"]
        for ident in ids:
            self.cli("new", "primitive", ident, "--author", "acme", "--package", "--dir", self.root / "primitives")
            path = self.root / "primitives" / ident.replace(".", "_") / "primitive.py"
            text = path.read_text()
            begin = text.index("    def serve(self, request, context):")
            end = text.index("\nUserPrimitive =", begin)
            text = text[:begin] + '''    def init(self, config):
        from r2r.resources import ResourceSpec
        self.resources = self.create_resource_manager()
        self.resource = ResourceSpec.from_file(config["resource_file"])
    def execute(self):
        with self.resources.acquire(self.resource) as lease:
            return self.create_result(True).add_data("calibration", lease.value).add_data("fingerprint", lease.fingerprint)
''' + text[end:]
            path.write_text(text)
        sys.path.insert(0, str(self.root / "primitives"))
        pool = PrimitiveInstancePool()
        try:
            results = [pool.get_or_create(ident, {"resource_file": str(descriptor)}).execute({}) for ident in ids]
            self.assertTrue(all(result["success"] for result in results))
            self.assertEqual(results[0]["data"], results[1]["data"])
            self.assertEqual(results[0]["data"]["calibration"], {"offset": .25})
            self.assertEqual(len(list((self.root / "resources").rglob("calibration.json"))), 1)
        finally:
            pool.cleanup_all();sys.path.remove(str(self.root / "primitives"))
            for ident in ids:
                module = ident.replace(".", "_")
                sys.modules.pop(module, None);sys.modules.pop(module + ".primitive", None)

    def test_help_and_default_template_are_loadable(self):
        self.assertIn("resource", self.cli("new", "--help").stdout)
        self.assertIn("--source", self.cli("new", "resource", "--help").stdout)
        self.cli("new", "resource", "config")
        root = self.root / "resources/config/1.0.0"
        spec = ResourceSpec.from_file(root / "resource.json")
        self.assertEqual(self.descriptor(root)["uri"], "bundle://files/config.json")
        self.assertEqual(spec.uri, (root / "files/config.json").as_uri())
        self.assertEqual(spec.loader, "json")
        with ResourceManager(root) as manager, manager.acquire(spec) as lease:
            self.assertEqual(lease.value, {})
        text = (root / "README.md").read_text()
        self.assertIn("ResourceManager(resource_dir)", text)
        self.assertIn("ResourceSpec::from_file", text)

    def test_binary_file_uri_is_encoded_and_digest_matches(self):
        source = self.root / "权重 #?%.bin"
        source.write_bytes(bytes(range(256)))
        self.cli("new", "resource", "weights", "--source", source, "--version", "v2",
                 "--kind", "weights", "--cost", "8", "--option", 'device="cuda:0"',
                 "--option", "batch=2", "--option", "nested={\"enabled\":true}")
        root = self.root / "resources/weights/v2"
        spec = ResourceSpec.from_file(root / "resource.json")
        self.assertNotIn("#", spec.uri)
        self.assertEqual(spec.loader, "bytes")
        self.assertEqual(spec.cost, 8)
        self.assertEqual(spec.sha256, hashlib.sha256(source.read_bytes()).hexdigest())
        self.assertEqual(spec.options, {"device": "cuda:0", "batch": 2, "nested": {"enabled": True}})
        with ResourceManager(root) as manager, manager.acquire(spec) as lease:
            self.assertEqual(lease.value, source.read_bytes())
        (root / "files" / source.name).write_bytes(b"changed")
        with ResourceManager(root) as manager:
            with self.assertRaises(ResourceIntegrityError):
                manager.acquire(spec)

    def test_directory_bundle_has_relative_manifest_and_custom_loader(self):
        source = self.root / "source"
        (source / "nested").mkdir(parents=True)
        (source / "config.json").write_text('{"gain":2}')
        (source / "nested/weights").write_bytes(b"weights")
        self.cli("new", "resource", "policy", "--source", source, "--kind", "policy", "--loader", "policy")
        root = self.root / "resources/policy/1.0.0"
        spec = ResourceSpec.from_file(root / "resource.json")
        self.assertEqual(spec.files, {name: hashlib.sha256((source / name).read_bytes()).hexdigest()
                                   for name in ("config.json", "nested/weights")})
        self.assertEqual(self.descriptor(root)["uri"], "bundle://files")
        self.assertEqual(spec.uri, (root / "files").as_uri())
        moved = self.root / "relocated"
        shutil.copytree(root, moved)
        with ResourceManager(moved) as manager:
            manager.register_loader("policy", BundleLoader())
            with manager.acquire(ResourceSpec.from_file(moved / "resource.json")) as lease:
                self.assertEqual(lease.value, '{"gain":2}')

    def test_invalid_arguments_create_no_resource_package(self):
        cases = [(), ("../escape",), ("bad/name",), ("bad name",),
                 ("ok", "--version", ".."), ("ok", "--version", "../x"),
                 ("ok", "--kind", "bad:type"), ("ok", "--cost", "-1"),
                 ("ok", "--cost", "2junk"), ("ok", "--cost", "9223372036854775808"),
                 ("ok", "--option", "x=NaN"), ("ok", "--option", "x=hello"),
                 ("ok", "--option", "x=1", "--option", "x=2"),
                 ("ok", "--source"), ("ok", "--unknown"),
                 ("ok", "--loader", ""), ("ok", "--source", ""),
                 ("ok", "--package-dir", ""),
                 ("ok", "--dir", "out", "--package-dir", "pkg")]
        for args in cases:
            with self.subTest(args=args):
                self.cli("new", "resource", *args, ok=False)
        self.assertFalse((self.root / "resources").exists())

    def test_directory_requires_explicit_custom_loader(self):
        source = self.root / "source";source.mkdir()
        (source / "config.json").write_text("{}")
        self.cli("new", "resource", "model", "--source", source, ok=False)
        for loader in ("json", "bytes"):
            self.cli("new", "resource", "model", "--source", source, "--loader", loader, ok=False)
        self.assertFalse((self.root / "resources").exists())

    def test_source_errors_preserve_existing_resource_and_manifest(self):
        package = self.create_primitive()
        self.cli("new", "resource", "config", "--package-dir", package)
        root = package / "assets/resources/config/1.0.0"
        old = {path.relative_to(root): path.read_bytes() for path in root.rglob("*") if path.is_file()}
        manifest = (package / "r2r_package.yaml").read_bytes()
        for source in (self.root / "missing", self.root / "empty", self.root / "linked"):
            if source.name == "empty": source.mkdir()
            if source.name == "linked": source.symlink_to(root / "files/config.json")
            with self.subTest(source=source):
                self.cli("new", "resource", "config", "--source", source, "--loader", "json",
                         "--package-dir", package, "--force", ok=False)
                self.assertEqual((package / "r2r_package.yaml").read_bytes(), manifest)
                self.assertEqual({path.relative_to(root): path.read_bytes() for path in root.rglob("*") if path.is_file()}, old)
        directory = self.root / "partial-source";directory.mkdir()
        (directory / "ok.json").write_text("{}")
        (directory / "link").symlink_to(root / "files/config.json")
        self.cli("new", "resource", "config", "--source", directory, "--loader", "custom",
                 "--package-dir", package, "--force", ok=False)
        self.assertEqual((package / "r2r_package.yaml").read_bytes(), manifest)
        self.assertEqual({path.relative_to(root): path.read_bytes() for path in root.rglob("*") if path.is_file()}, old)
        self.assertFalse(list(root.parent.glob(".r2r-resource-*")))

    def test_force_replaces_only_matching_version_and_deduplicates_assets(self):
        package = self.create_primitive()
        self.cli("new", "resource", "policy", "--package-dir", package)
        self.cli("new", "resource", "policy", "--version", "2", "--package-dir", package)
        original = package / "assets/resources/policy/1.0.0"
        other_version = package / "assets/resources/policy/2/resource.json"
        snapshot = other_version.read_bytes()
        self.cli("new", "resource", "policy", "--package-dir", package, ok=False)
        source = self.root / "new.bin";source.write_bytes(b"new")
        self.cli("new", "resource", "policy", "--package-dir", package, "--source", source, "--force")
        self.assertFalse((original / "files/config.json").exists())
        self.assertEqual(other_version.read_bytes(), snapshot)
        assets = yaml.safe_load((package / "r2r_package.yaml").read_text())["assets"]
        self.assertEqual(len(set(assets)), len(assets))
        self.assertNotIn("assets/resources/policy/1.0.0/files/config.json", assets)
        self.assertIn("assets/resources/policy/1.0.0/files/new.bin", assets)
        fake = self.root / "resources/fake/1.0.0";fake.mkdir(parents=True)
        (fake / "user-data").write_text("keep")
        self.cli("new", "resource", "fake", "--force", ok=False)
        self.assertEqual((fake / "user-data").read_text(), "keep")

    def test_symlinks_overlap_and_invalid_packages_are_rejected(self):
        outside = self.root / "outside";outside.mkdir()
        (self.root / "resources").symlink_to(outside, target_is_directory=True)
        self.cli("new", "resource", "escape", ok=False)
        self.assertEqual(list(outside.iterdir()), [])
        (self.root / "resources").unlink()
        source = self.root / "source";source.mkdir()
        (source / "link").symlink_to(outside)
        self.cli("new", "resource", "x", "--source", source, "--loader", "bundle", ok=False)
        self.cli("new", "resource", "x", "--source", source, "--loader", "bundle", "--dir", source, ok=False)
        self.cli("new", "resource", "x", "--package-dir", outside, ok=False)
        package = self.create_primitive()
        (package / "r2r_package.yaml").write_text("id: R2R.Test.Resource__acme\nassets: bad\n")
        self.cli("new", "resource", "x", "--package-dir", package, ok=False)
        self.assertFalse((package / "assets/resources/x").exists())

    def test_manifest_metadata_quotes_and_comments_are_preserved(self):
        package = self.create_primitive("cpp")
        manifest = package / "r2r_package.yaml"
        text = manifest.read_text()
        text = text.replace('version: "0.1.0"', 'version: "1"')
        text = text.replace('author: "acme"', 'author: "123"')
        text += '# deployment notes\n'
        manifest.write_text(text)
        self.cli("new", "resource", "config", "--package-dir", package)
        self.assertTrue(manifest.read_text().startswith(text))
        data = yaml.safe_load(manifest.read_text())
        self.assertEqual(data["version"], "1")
        self.assertEqual(data["author"], "123")
        # The CLI Native package parser must still accept metadata as strings.
        self.cli("build", package, "--sdk", BUILD / "sdk")

    def test_embedded_python_resource_survives_pack_install(self):
        package = self.create_primitive()
        source = self.root / "config.json";source.write_text('{"gain":4}')
        self.cli("new", "resource", "config", "--source", source, "--loader", "json", "--package-dir", package)
        archive = self.root / "primitive.tar.gz"
        self.cli("pack", package, "--out", archive)
        installed = self.root / "installed"
        self.cli("install", archive, "--dir", installed)
        moved = installed / package.name
        relative = "assets/resources/config/1.0.0"
        spec = ResourceSpec.from_file(moved / relative / "resource.json")
        with ResourceManager(moved) as manager, manager.acquire(spec) as lease:
            self.assertEqual(lease.value, {"gain": 4})
        assets = yaml.safe_load((moved / "r2r_package.yaml").read_text())["assets"]
        self.assertTrue(all((moved / asset).is_file() for asset in assets))

    def test_embedded_cpp_resource_build_pack_install_and_consume(self):
        package = self.create_primitive("cpp")
        self.cli("new", "resource", "config", "--package-dir", package)
        shared_source = self.root / "shared.json";shared_source.write_text('{"offset":0.75}')
        self.cli("new", "resource", "shared", "--source", shared_source, "--loader", "json")
        shared_descriptor = self.root / "resources/shared/1.0.0/resource.json"
        (package / "primitive.cpp").write_text('''#include <r2r/primitive.hpp>
#include <r2r/resources.hpp>
r2r::Json execute(r2r::Context&) {
    namespace rr=r2r::resources;
    auto root=rr::package_directory();
    auto spec=rr::ResourceSpec::from_file(root/"assets/resources/config/1.0.0/resource.json");
    rr::ResourceManager manager(root);
    auto lease=manager.acquire(spec);
    auto shared=manager.acquire(rr::ResourceSpec::from_file(SHARED_DESCRIPTOR));
    return {{"config",lease.value<r2r::Json>()},{"shared",shared.value<r2r::Json>()},
            {"shared_fingerprint",shared.fingerprint()}};
}
R2R_PRIMITIVE(execute)
'''.replace('SHARED_DESCRIPTOR', json.dumps(str(shared_descriptor))))
        self.cli("build", package, "--sdk", BUILD / "sdk")
        archive = self.root / "native.tar.gz"
        self.cli("pack", package, "--out", archive)
        self.cli("install", archive, "--dir", self.root / "installed")
        worker_path = ROOT / "examples/resource_inference/tests/run_workers.py"
        module_spec = importlib.util.spec_from_file_location("resource_worker_test", worker_path)
        module = importlib.util.module_from_spec(module_spec);module_spec.loader.exec_module(module)
        with (self.root / "worker.log").open("w+") as log:
            worker = module.Worker(BUILD / "bin/r2r_native_worker", self.root / "installed" / package.name,
                                   "R2R.Test.Resource__acme", self.environment, log)
            try:
                result = worker.call()
                self.assertTrue(result["success"], result)
                self.assertEqual(result["data"]["config"], {})
                with ResourceManager(self.root / "python-primitive") as manager, manager.acquire(ResourceSpec.from_file(shared_descriptor)) as lease:
                    self.assertEqual(result["data"]["shared"], lease.value)
                    self.assertEqual(result["data"]["shared_fingerprint"], lease.fingerprint)
            finally:
                worker.close()


if __name__ == "__main__":
    unittest.main()
