"""Typed-by-loader resources with deterministic identity and scoped ownership.

Descriptors contain data, never import paths. Register application loaders and
resolvers explicitly. No model framework or network client is required by R2R.
"""
from __future__ import annotations

import hashlib
import json
import re
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable, Dict, Mapping, Optional
from urllib.parse import unquote, urlsplit

__all__ = [
    "ResourceSpec", "ResolvedResource", "ResourceContext", "ResourceResolver",
    "ResourceLoader", "ResourceManager", "ResourceLease", "FileResolver",
    "BytesLoader", "JsonLoader", "ResourceError", "ResourceConfigError",
    "ResourceIntegrityError", "ResourceLoadError", "ResourceCleanupError",
    "ResourceBusy", "ResourceClosed", "ResourceCancelled",
]


class ResourceError(RuntimeError):
    """Base error for resource operations."""


class ResourceConfigError(ResourceError, ValueError):
    pass


class ResourceIntegrityError(ResourceError):
    pass


class ResourceLoadError(ResourceError):
    pass


class ResourceCleanupError(ResourceError):
    pass


class ResourceBusy(ResourceError):
    """Capacity is held by live leases; nothing may be evicted."""


class ResourceClosed(ResourceError):
    pass


class ResourceCancelled(ResourceError):
    pass


def _canonical(value):
    def check(item):
        if isinstance(item, dict):
            if not all(isinstance(key, str) for key in item):
                raise ResourceConfigError("resource JSON object keys must be strings")
            for child in item.values():
                check(child)
        elif isinstance(item, list):
            for child in item:
                check(child)
        elif item is not None and type(item) not in (str, int, float, bool):
            raise ResourceConfigError("resource data must contain JSON values")
    check(value)
    try:
        return json.dumps(value, sort_keys=True, separators=(",", ":"),
                          ensure_ascii=False, allow_nan=False)
    except (TypeError, ValueError) as exc:
        raise ResourceConfigError("resource data must contain finite JSON values") from exc


def _text(value, label):
    if (not isinstance(value, str) or not value.strip() or len(value) > 4096
            or any(ord(c) < 32 or ord(c) == 127 for c in value)):
        raise ResourceConfigError(label + " must be a non-empty string without control characters")
    return value


def _name(value, label):
    if not isinstance(value, str) or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,127}", value):
        raise ResourceConfigError(label + " must match [A-Za-z0-9][A-Za-z0-9_.-]{0,127}")
    return value


def _digest(value, label):
    if not isinstance(value, str) or not re.fullmatch(r"[0-9a-fA-F]{64}", value):
        raise ResourceConfigError(label + " must be a SHA-256 hex digest")
    return value.lower()


def _relative(value):
    _text(value, "relative resource path")
    path = Path(value)
    if path.is_absolute() or ".." in path.parts or "\\" in value or not path.parts:
        raise ResourceConfigError("resource path must be relative and stay inside its root")
    return path


@dataclass(frozen=True, init=False)
class ResourceSpec:
    """Immutable JSON snapshot. ``options`` and ``to_dict`` return fresh copies."""
    _json: str

    def __init__(self, document: Mapping[str, Any]):
        if not isinstance(document, Mapping):
            raise ResourceConfigError("resource descriptor must be an object")
        data = json.loads(_canonical(dict(document)))
        allowed = {"schema_version", "id", "kind", "version", "uri", "loader",
                   "options", "sha256", "files", "cost"}
        unknown = set(data) - allowed
        if unknown:
            raise ResourceConfigError("unknown resource fields: " + ", ".join(sorted(unknown)))
        if data.get("schema_version") != "r2r.resource.v1":
            raise ResourceConfigError("schema_version must be r2r.resource.v1")
        for field in ("id", "version", "uri"):
            _text(data.get(field), field)
        _name(data.get("kind"), "kind")
        _name(data.get("loader"), "loader")
        try:
            scheme = urlsplit(data["uri"]).scheme
        except ValueError as exc:
            raise ResourceConfigError("invalid resource URI") from exc
        if not scheme or data["uri"].split(":", 1)[0] != scheme:
            raise ResourceConfigError("uri must have an explicit lowercase scheme, e.g. package:// or file:///")
        if not isinstance(data.setdefault("options", {}), dict):
            raise ResourceConfigError("options must be an object")
        cost = data.setdefault("cost", 1)
        if type(cost) is not int or not 0 <= cost <= 9223372036854775807:
            raise ResourceConfigError("cost must be an integer between 0 and 2^63-1")
        if "sha256" in data:
            data["sha256"] = _digest(data["sha256"], "sha256")
        files = data.setdefault("files", {})
        if not isinstance(files, dict):
            raise ResourceConfigError("files must map relative paths to SHA-256 digests")
        normalized = {}
        for name, digest in files.items():
            path = _relative(name).as_posix()
            if path in normalized:
                raise ResourceConfigError("duplicate normalized file path: " + path)
            normalized[path] = _digest(digest, "files." + name)
        data["files"] = normalized
        object.__setattr__(self, "_json", _canonical(data))

    @classmethod
    def from_reference(cls, reference):
        """Resolve an immutable package installed by the owner node Daemon.

        This only reads a descriptor. acquire() still validates and hashes content
        and invokes a loader registered by the primitive, on its owner thread.
        """
        import os
        if not isinstance(reference, str) or not re.fullmatch(r'resource://[0-9a-f]{64}', reference):
            raise ResourceConfigError('expected resource://<package SHA-256>')
        root = os.environ.get('R2R_RESOURCE_STORE')
        if not root:
            data = os.environ.get('XDG_DATA_HOME') or str(Path.home() / '.local/share')
            root = str(Path(data) / 'r2r/resources')
        directory = Path(root).absolute() / reference[len('resource://'):]
        if directory.is_symlink():
            raise ResourceConfigError('installed package must not be a symlink')
        try:
            record = json.loads((directory / '.r2r-installed.json').read_text(encoding='utf-8'))
            document = json.loads((directory / 'resource.json').read_text(encoding='utf-8'))
            if (record.get('package_id') != reference[len('resource://'):]
                    or record.get('descriptor') != document or not document.get('sha256')):
                raise ResourceIntegrityError('installed resource descriptor was modified')
        except (OSError, ValueError, TypeError, AttributeError) as exc:
            raise ResourceConfigError('cannot read installed resource package') from exc
        return cls.from_file(directory / 'resource.json')

    @classmethod
    def from_file(cls, path):
        """Read a descriptor; bundle:// is relative to that descriptor's directory.

        This makes independent resource packages portable across primitives and
        process working directories. package:// retains primitive-relative meaning.
        """
        try:
            descriptor = Path(path).resolve()
            spec = cls(json.loads(descriptor.read_text(encoding="utf-8")))
            if urlsplit(spec.uri).scheme == "bundle":
                parsed = urlsplit(spec.uri)
                if not spec.uri.startswith("bundle://") or parsed.query or parsed.fragment:
                    raise ResourceConfigError("bundle URI must be bundle://<relative path> without query/fragment")
                root = descriptor.parent
                relative = _relative(unquote(spec.uri[len("bundle://"):]))
                cursor = root
                for part in relative.parts:
                    cursor = cursor / part
                    if cursor.is_symlink():
                        raise ResourceConfigError("bundle URI must not traverse symlinks")
                target = (root / relative).resolve()
                if target != root and root not in target.parents:
                    raise ResourceConfigError("bundle resource escapes descriptor directory")
                document = spec.to_dict()
                document["uri"] = target.as_uri()
                return cls(document)
            return spec
        except (OSError, ValueError) as exc:
            raise ResourceConfigError("cannot read resource descriptor: " + str(path)) from exc

    def to_dict(self):
        return json.loads(self._json)

    @property
    def id(self): return self.to_dict()["id"]
    @property
    def kind(self): return self.to_dict()["kind"]
    @property
    def version(self): return self.to_dict()["version"]
    @property
    def uri(self): return self.to_dict()["uri"]
    @property
    def loader(self): return self.to_dict()["loader"]
    @property
    def options(self): return self.to_dict()["options"]
    @property
    def cost(self): return self.to_dict()["cost"]
    @property
    def sha256(self): return self.to_dict().get("sha256")
    @property
    def files(self): return self.to_dict()["files"]


@dataclass(frozen=True)
class ResourceContext:
    package_dir: Path
    cancelled: Callable[[], bool] = lambda: False

    def check_cancelled(self):
        if self.cancelled():
            raise ResourceCancelled("resource operation cancelled")


@dataclass(frozen=True)
class ResolvedResource:
    spec: ResourceSpec
    fingerprint: str
    path: Optional[Path] = None
    data: Any = None


class ResourceResolver:
    """Resolve a source to a stable fingerprint and a loader input.

    Custom resolvers enforce their own integrity rules. Resolution must not own
    handles needing cleanup: allocate those in the loader instead.
    """
    def resolve(self, spec: ResourceSpec, context: ResourceContext) -> ResolvedResource:
        raise NotImplementedError


class ResourceLoader:
    """Create a usable value, including validation/warmup, and release it.

    If load fails after allocating something, load must clean that partial state.
    R2R owns only values returned successfully. Bump version when semantics change.
    """
    version = "1"

    def load(self, resource: ResolvedResource, context: ResourceContext) -> Any:
        raise NotImplementedError

    def unload(self, value: Any) -> None:
        pass


class FileResolver(ResourceResolver):
    """Package/local files and directories, with content SHA-256 identity.

    Fingerprints stream file contents on resolution; metadata alone cannot prove
    content identity (rapid same-size writes can share timestamps).
    A directory fingerprint hashes the canonical sorted [relative-path, digest]
    list of *all* regular files. Symlinks inside directories are rejected.
    """
    @staticmethod
    def _stamp(path):
        stat = path.stat()
        return (stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns, stat.st_ctime_ns)

    def _hash(self, path, context):
        context.check_cancelled()
        before = self._stamp(path)
        digest = hashlib.sha256()
        with path.open("rb") as stream:
            while True:
                context.check_cancelled()
                chunk = stream.read(1024 * 1024)
                if not chunk:
                    break
                digest.update(chunk)
        if before != self._stamp(path):
            raise ResourceIntegrityError("resource changed while hashing: " + str(path))
        return digest.hexdigest()

    def resolve(self, spec, context):
        context.check_cancelled()
        uri = spec.uri
        parsed = urlsplit(uri)
        if parsed.query or parsed.fragment:
            raise ResourceConfigError("file/package URI must not contain a query or fragment")
        if parsed.scheme == "package":
            relative = _relative(unquote(uri[len("package://"):]))
            root = context.package_dir.resolve()
            path = (root / relative).resolve()
            if path != root and root not in path.parents:
                raise ResourceConfigError("package resource escapes package_dir")
        elif parsed.scheme == "file":
            if not uri.startswith("file://"):
                raise ResourceConfigError("file URI must start with file://")
            if parsed.netloc not in ("", "localhost"):
                raise ResourceConfigError("file URI must refer to the local host")
            path = Path(unquote(parsed.path))
            if not path.is_absolute():
                raise ResourceConfigError("file URI must have an absolute path")
            path = path.resolve()
        else:
            raise ResourceConfigError("FileResolver only supports package and file URIs")
        try:
            if path.is_file():
                if spec.files:
                    raise ResourceConfigError("files manifest requires a directory resource")
                fingerprint = self._hash(path, context)
            elif path.is_dir():
                manifest = {}
                for child in sorted(path.rglob("*")):
                    context.check_cancelled()
                    if child.is_symlink():
                        raise ResourceConfigError("symlinks inside resource directories are unsupported: " + str(child))
                    if child.is_file():
                        manifest[child.relative_to(path).as_posix()] = self._hash(child, context)
                    elif not child.is_dir():
                        raise ResourceConfigError("resource directory contains a non-regular file")
                for name, expected in spec.files.items():
                    if manifest.get(name) != expected:
                        raise ResourceIntegrityError("resource file missing or SHA-256 mismatch: " + name)
                fingerprint = hashlib.sha256(_canonical([list(item) for item in sorted(manifest.items())]).encode("utf-8")).hexdigest()
            else:
                raise ResourceConfigError("resource is not a file or directory: " + str(path))
        except OSError as exc:
            raise ResourceConfigError("cannot resolve resource: " + str(path)) from exc
        if spec.sha256 and fingerprint != spec.sha256:
            raise ResourceIntegrityError("resource SHA-256 mismatch: " + spec.id)
        return ResolvedResource(spec, fingerprint, path)


class BytesLoader(ResourceLoader):
    def load(self, resource, context):
        if resource.path is None or not resource.path.is_file():
            raise ResourceConfigError("bytes loader requires a file")
        chunks = []
        with resource.path.open("rb") as stream:
            while True:
                context.check_cancelled()
                chunk = stream.read(1024 * 1024)
                if not chunk:
                    return b"".join(chunks)
                chunks.append(chunk)


class JsonLoader(BytesLoader):
    def load(self, resource, context):
        return json.loads(super().load(resource, context).decode("utf-8"))


@dataclass
class _Entry:
    key: str
    resource: ResolvedResource
    loader: ResourceLoader
    value: Any
    refs: int = 1
    last_used: float = 0.0


@dataclass
class _Pending:
    done: bool = False
    error: Optional[BaseException] = None


class ResourceLease:
    """One pin on a cache entry. Use ``with`` or close explicitly."""
    def __init__(self, manager, entry):
        self._manager = manager
        self._entry = entry
        self._lock = threading.Lock()
        self._closed = False

    @property
    def key(self): return self._entry.key
    @property
    def spec(self): return self._entry.resource.spec
    @property
    def fingerprint(self): return self._entry.resource.fingerprint
    @property
    def value(self):
        if self._closed:
            raise ResourceClosed("resource lease has been closed")
        return self._entry.value

    def close(self):
        with self._lock:
            if self._closed:
                return
            self._closed = True
        self._manager._release(self._entry)

    def __enter__(self):
        if self._closed:
            raise ResourceClosed("resource lease has been closed")
        return self

    def __exit__(self, *args):
        self.close()


class ResourceManager:
    """Instance-scoped, thread-safe cache of arbitrary loader-owned values.

    Capacity covers loaded entries, including pinned entries. Cost is an explicit
    admission estimate in application-defined units, not measured GPU memory.
    Cache misses serialize loading/eviction; hits may pin ready entries while
    another resource loads. Loaders must not recursively acquire on this manager.
    """
    def __init__(self, package_dir, *, max_entries=2, budget=None, cancelled=lambda: False):
        if type(max_entries) is not int or max_entries < 1:
            raise ResourceConfigError("max_entries must be a positive integer")
        if budget is not None and (type(budget) is not int or budget < 1):
            raise ResourceConfigError("budget must be a positive integer")
        self.context = ResourceContext(Path(package_dir).resolve(), cancelled)
        self.max_entries = max_entries
        self.budget = budget
        self._condition = threading.Condition(threading.RLock())
        self._entries: Dict[str, _Entry] = {}
        self._pending: Dict[str, _Pending] = {}
        self._loaders = {"bytes": BytesLoader(), "json": JsonLoader()}
        resolver = FileResolver()
        self._resolvers = {"file": resolver, "package": resolver}
        self._transition = False
        self._owner = None
        self._closed = False
        self._broken = False

    def _check(self):
        if self._closed:
            raise ResourceClosed("resource manager is closed")
        if self._broken:
            raise ResourceCleanupError("resource manager cannot admit resources after an unload failure")
        self.context.check_cancelled()

    def register_loader(self, name, loader):
        _name(name, "loader name")
        _text(getattr(loader, "version", None), "loader version")
        if not callable(getattr(loader, "load", None)) or not callable(getattr(loader, "unload", None)):
            raise ResourceConfigError("loader must implement load and unload")
        with self._condition:
            self._check()
            if name in self._loaders:
                raise ResourceConfigError("loader already registered: " + name)
            self._loaders[name] = loader

    def register_resolver(self, scheme, resolver):
        if not isinstance(scheme, str) or not re.fullmatch(r"[a-z][a-z0-9+.-]*", scheme):
            raise ResourceConfigError("resolver scheme must be lowercase URI scheme syntax")
        if not callable(getattr(resolver, "resolve", None)):
            raise ResourceConfigError("resolver must implement resolve")
        with self._condition:
            self._check()
            if scheme in self._resolvers:
                raise ResourceConfigError("resolver already registered: " + scheme)
            self._resolvers[scheme] = resolver

    def _resolve(self, spec):
        scheme = urlsplit(spec.uri).scheme
        with self._condition:
            self._check()
            resolver = self._resolvers.get(scheme)
            loader = self._loaders.get(spec.loader)
        if resolver is None:
            if scheme == "bundle":
                raise ResourceConfigError("bundle:// requires ResourceSpec.from_file() to locate its descriptor directory")
            raise ResourceConfigError("no registered resolver for scheme: " + scheme)
        if loader is None:
            raise ResourceConfigError("no registered loader: " + spec.loader)
        try:
            resource = resolver.resolve(spec, self.context)
        except ResourceError:
            raise
        except Exception as exc:
            raise ResourceConfigError("resource resolution failed: " + spec.id) from exc
        if not isinstance(resource, ResolvedResource) or resource.spec != spec:
            raise ResourceConfigError("resolver must return ResolvedResource with the requested spec")
        _text(resource.fingerprint, "resolved fingerprint")
        key = hashlib.sha256(_canonical({"spec": spec.to_dict(),
            "fingerprint": resource.fingerprint, "loader_version": loader.version}).encode("utf-8")).hexdigest()
        return resource, loader, key

    def _victims(self, spec):
        if self.budget is not None and spec.cost > self.budget:
            raise ResourceBusy("resource cost exceeds manager budget")
        count = len(self._entries) + 1
        cost = sum(entry.resource.spec.cost for entry in self._entries.values()) + spec.cost
        victims = []
        for entry in sorted(self._entries.values(), key=lambda item: item.last_used):
            if count <= self.max_entries and (self.budget is None or cost <= self.budget):
                break
            if entry.refs == 0:
                victims.append(entry)
                count -= 1
                cost -= entry.resource.spec.cost
        if count > self.max_entries or (self.budget is not None and cost > self.budget):
            raise ResourceBusy("resource capacity is pinned by active leases")
        for entry in victims:
            del self._entries[entry.key]
        return victims

    def _dispose(self, entries):
        errors = []
        for entry in entries:
            try:
                entry.loader.unload(entry.value)
                entry.value = None
            except BaseException as exc:
                errors.append(exc)
        if errors:
            with self._condition:
                self._broken = True
            raise ResourceCleanupError("failed to unload %d resource(s)" % len(errors)) from errors[0]

    def inspect(self, descriptor):
        """Resolve and fingerprint a resource without loading its value.

        The descriptor must remain immutable while in use. Custom resolvers and
        loader versions participate in the same cache identity as acquire().
        """
        with self._condition:
            self._check()
        spec = descriptor if isinstance(descriptor, ResourceSpec) else ResourceSpec(descriptor)
        resource, _, key = self._resolve(spec)
        return {"fingerprint": resource.fingerprint, "cache_key": key}

    def acquire(self, descriptor):
        spec = descriptor if isinstance(descriptor, ResourceSpec) else ResourceSpec(descriptor)
        resource, loader, key = self._resolve(spec)
        with self._condition:
            while True:
                self._check()
                entry = self._entries.get(key)
                if entry is not None:
                    entry.refs += 1
                    entry.last_used = time.monotonic()
                    return ResourceLease(self, entry)
                if self._owner == threading.get_ident():
                    raise ResourceConfigError("loaders must not recursively acquire on their own manager")
                pending = self._pending.get(key)
                if pending is not None:
                    while not pending.done:
                        self._check()
                        self._condition.wait(0.05)
                    if pending.error is not None:
                        raise ResourceLoadError("concurrent resource load failed: " + spec.id) from pending.error
                    continue
                if self._transition:
                    self._condition.wait(0.05)
                    continue
                victims = self._victims(spec)
                self._transition = True
                self._owner = threading.get_ident()
                pending = _Pending()
                self._pending[key] = pending
                break
        error = None
        loaded = None
        owns_value = False
        try:
            self._dispose(victims)
            self.context.check_cancelled()
            loaded = loader.load(resource, self.context)
            owns_value = True
            self.context.check_cancelled()
            # A loader may take seconds: do not publish a value loaded from files
            # changed during that interval. Custom resolvers must be repeatable.
            _, _, after_key = self._resolve(spec)
            if key != after_key:
                raise ResourceIntegrityError("resource changed during loading: " + spec.id)
            with self._condition:
                self._check()
                entry = _Entry(key, resource, loader, loaded, last_used=time.monotonic())
                self._entries[key] = entry
                owns_value = False
                return ResourceLease(self, entry)
        except BaseException as exc:
            error = exc
            if owns_value:
                try:
                    self._dispose([_Entry(key, resource, loader, loaded)])
                except ResourceCleanupError as cleanup_error:
                    error = cleanup_error
                    raise cleanup_error from exc
            if isinstance(exc, (ResourceError, KeyboardInterrupt, SystemExit)):
                raise
            error = ResourceLoadError("resource load failed: " + spec.id)
            raise error from exc
        finally:
            with self._condition:
                pending.error = error
                pending.done = True
                self._pending.pop(key, None)
                self._transition = False
                self._owner = None
                self._condition.notify_all()

    def _release(self, entry):
        with self._condition:
            entry.refs -= 1
            entry.last_used = time.monotonic()
            dispose = self._closed and entry.refs == 0
            if dispose:
                self._entries.pop(entry.key, None)
            self._condition.notify_all()
        if dispose:
            self._dispose([entry])

    def clear_idle(self):
        """Release idle entries. Active leases remain valid."""
        with self._condition:
            if self._transition:
                raise ResourceBusy("a resource load or eviction is in progress")
            entries = [entry for entry in self._entries.values() if entry.refs == 0]
            for entry in entries:
                del self._entries[entry.key]
            self._transition = True
            self._owner = threading.get_ident()
        try:
            self._dispose(entries)
            return len(entries)
        finally:
            with self._condition:
                self._transition = False
                self._owner = None
                self._condition.notify_all()

    def snapshot(self):
        with self._condition:
            return {"closed": self._closed, "unload_failed": self._broken,
                "max_entries": self.max_entries, "budget": self.budget,
                "entries": [{"key": entry.key, "id": entry.resource.spec.id,
                    "version": entry.resource.spec.version, "kind": entry.resource.spec.kind,
                    "fingerprint": entry.resource.fingerprint, "refs": entry.refs,
                    "cost": entry.resource.spec.cost} for entry in self._entries.values()],
                "loading_keys": list(self._pending)}

    def close(self):
        """Stop admission and dispose idle values. Live leases defer disposal.

        An in-progress load cannot publish after close. Its returned value is
        disposed; cancellation during load uses the supplied callback.
        """
        with self._condition:
            self._closed = True
            entries = [entry for entry in self._entries.values() if entry.refs == 0]
            for entry in entries:
                del self._entries[entry.key]
            self._condition.notify_all()
        self._dispose(entries)

    def __enter__(self):
        with self._condition:
            self._check()
        return self

    def __exit__(self, *args):
        self.close()
