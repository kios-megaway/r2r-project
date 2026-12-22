"""Trusted deployment configuration. Workflow documents cannot choose code imports."""
import hashlib
import importlib.util
import os
from pathlib import Path
import sys

from .__main__ import load
from .contracts import canonical, object_fields, check_schema


def sdk():
    root = Path(__file__).resolve().parents[1]
    for path in (root / 'python_runtime', root / 'r2r_core/python_runtime'):
        if (path / 'r2r/resources.py').is_file():
            if str(path) not in sys.path:
                sys.path.insert(0, str(path))
            break
    from r2r.resources import ResourceManager, ResourceSpec
    return ResourceManager, ResourceSpec


class Deployment:
    def __init__(self, path):
        self.path = Path(path).resolve()
        self.root = self.path.parent
        self.doc = load(self.path)
        object_fields(self.doc, {'schema_version', 'state_dir', 'workflows', 'targets'},
                      {'resources', 'resource_setup', 'max_resource_entries', 'stop_timeout_s'}, 'deployment')
        if self.doc['schema_version'] != 'r2r.workflow.deployment.v1':
            raise ValueError('unsupported workflow deployment version')
        self.state = (self.root / self.doc['state_dir']).resolve()
        self.state.mkdir(parents=True, exist_ok=True, mode=0o700)
        if self.state.stat().st_uid != os.getuid() or self.state.stat().st_mode & 0o077:
            raise ValueError('workflow state_dir must be owned by this user with mode 0700')
        self.authority_socket = self.state / 'authority.sock'
        if len(str(self.authority_socket).encode()) > 100:
            raise ValueError('state_dir is too long for Unix sockets; use a shorter absolute path')
        if not isinstance(self.doc['targets'], dict) or not isinstance(self.doc['workflows'], dict):
            raise ValueError('targets and workflows must be mappings')
        self.identity = hashlib.sha256(canonical(self.doc).encode()).hexdigest()
        self._modules = {}

    def file(self, name):
        return (self.root / name).resolve()

    def factory(self, entry):
        object_fields(entry, {'module', 'factory'}, set(), 'factory')
        path = self.file(entry['module'])
        if path not in self._modules:
            name = '_r2r_managed_' + hashlib.sha256(str(path).encode()).hexdigest()
            spec = importlib.util.spec_from_file_location(name, path, submodule_search_locations=[str(path.parent)])
            module = importlib.util.module_from_spec(spec)
            sys.modules[name] = module
            # Execute the inspected entry source directly; timestamp-based bytecode
            # caches must not select older code under the new deployment identity.
            exec(compile(path.read_bytes(), str(path), 'exec'), module.__dict__)
            self._modules[path] = module
        factory = getattr(self._modules[path], entry['factory'])
        if not callable(factory):
            raise ValueError('deployment factory must be callable')
        return factory

    def target(self, name):
        entry = self.doc['targets'][name]
        object_fields(entry, {'factory', 'version', 'input_schema', 'output_schema'},
                      {'devices', 'resources', 'options', 'author', 'summary'}, 'target')
        sdk()
        from r2r.spec_validation import validate_id
        error = validate_id(name)
        if error:
            raise ValueError(error)
        if '__' in name and entry.get('author', name.split('__')[1]) != name.split('__')[1]:
            raise ValueError('managed target author does not match ID suffix')
        if not isinstance(entry['version'], str) or not 1 <= len(entry['version']) <= 128:
            raise ValueError('target version must be a nonempty string')
        check_schema(entry['input_schema'], 'target.input_schema')
        check_schema(entry['output_schema'], 'target.output_schema')
        import re
        for key in ('devices', 'resources'):
            values = entry.get(key, [])
            if (not isinstance(values, list) or any(not isinstance(v, str) or not v for v in values)
                    or len(set(values)) != len(values)):
                raise ValueError('target ' + key + ' must be a list of unique nonempty strings')
        if any(not re.fullmatch(r'[A-Za-z][A-Za-z0-9_.:/-]{0,127}', v) for v in entry.get('devices', [])):
            raise ValueError('invalid target device identifier')
        if not isinstance(entry.get('options', {}), dict):
            raise ValueError('target options must be an object')
        object_fields(entry['factory'], {'module', 'factory'}, set(), 'target.factory')
        return entry

    def worker_socket(self, name):
        return self.state / ('w-' + hashlib.sha256(name.encode()).hexdigest()[:16] + '.sock')

    def worker_identity(self, name):
        entry = self.target(name)
        # Changes to implementation or deployment cannot silently reuse a resident worker.
        code = self.file(entry['factory']['module']).read_bytes()
        return hashlib.sha256(self.identity.encode() + code + name.encode()).hexdigest()

    def resource_catalog(self, *, metadata_only=False):
        from .resource_pins import ResourceCatalog
        Manager, Spec = sdk()
        manager = Manager(self.root, max_entries=self.doc.get('max_resource_entries', 8))
        try:
            if 'resource_setup' in self.doc:
                self.factory(self.doc['resource_setup'])(manager)
            specs = [Spec.from_file(self.file(p)) for p in self.doc.get('resources', [])]
            return manager, ResourceCatalog(manager, specs, metadata_only=metadata_only)
        except BaseException:
            manager.close()
            raise
