"""Cache initialized primitive instances and manage their lifecycles.

Instances can retain expensive models, hardware handles, and connections across
calls. The pool supports init/execute/cleanup, health checks, idle expiry, and
explicit unloading."""

import time
import copy
import logging
import threading
import importlib
from typing import Dict, Optional, Any
from dataclasses import dataclass
from datetime import datetime, timedelta

logger = logging.getLogger(__name__)


def _find_native_package():
    import sys
    from pathlib import Path
    for entry in sys.path:
        root = Path(entry or '.')
        if (root / 'native-build.json').is_file() and (root / 'r2r_package.yaml').is_file():
            return root
    return None


# Each Worker has one immutable script directory; detect its backend only once.
_native_package_root = _find_native_package()


def load_primitive_module(reference):
    """Import an exact release under its own module namespace."""
    if _native_package_root is not None:
        from r2r.native import load_native_module
        return load_native_module(reference, _native_package_root)
    if '@' not in reference:
        return importlib.import_module(reference.replace('.', '_'))
    from r2r.primitive_reference import split_reference
    from r2r.spec_validation import validate_id
    identity, version = split_reference(reference)
    if validate_id(identity):
        raise ValueError('invalid primitive identity')
    import hashlib
    from importlib import util
    from pathlib import Path
    import sys
    name = '_r2r_release_' + hashlib.sha256(reference.encode()).hexdigest()
    if name in sys.modules:
        return sys.modules[name]
    stem = identity.replace('.', '_')
    for directory in sys.path:
        base = Path(directory or '.')
        package = base / (stem + '@' + version)
        path = package / '__init__.py'
        locations = [str(package)]
        if not path.is_file():
            path = base / (stem + '@' + version + '.py')
            locations = None
        if not path.is_file():
            continue
        declaration = util.spec_from_file_location(name, str(path), submodule_search_locations=locations)
        module = util.module_from_spec(declaration)
        sys.modules[name] = module
        try:
            declaration.loader.exec_module(module)
            return module
        except BaseException:
            for key in list(sys.modules):
                if key == name or key.startswith(name + '.'):
                    sys.modules.pop(key, None)
            raise
    return importlib.import_module(stem)


@dataclass
class InstanceMetadata:
    """Example metadata"""
    primitive_id: str
    init_time: float
    last_used: float
    use_count: int
    init_config: dict
    initialized: bool


class PrimitiveInstance:
    """Original Example Packer"""

    def __init__(self, primitive_id: str, primitive_class):
        self.primitive_id = primitive_id
        self.primitive_class = primitive_class
        self.instance = None
        self.metadata = InstanceMetadata(
            primitive_id=primitive_id,
            init_time=0,
            last_used=0,
            use_count=0,
            init_config={},
            initialized=False
        )

    def init(self, config: dict = None) -> dict:
        """
        Examples of initializing primitive

        Args:
            config: Initialise Configuration

        Returns:
            {"success": bool, "message": str, "elapsed": float}
        """
        start = time.time()

        try:
            # Create instance
            self.instance = self.primitive_class()

            # Call init method (if available)
            if hasattr(self.instance, 'init'):
                logger.info(f"[InstancePool] Calling init() for {self.primitive_id}")
                result = self.instance.init(copy.deepcopy(config or {}))

                # Check return values
                if isinstance(result, dict):
                    if not result.get('success', True):
                        error_msg = result.get('message', 'Unknown error')
                        raise RuntimeError(f"Init returned failure: {error_msg}")
            else:
                logger.debug(f"[InstancePool] {self.primitive_id} has no init() method")

            # Mark as Initialized
            self.metadata.initialized = True
            self.metadata.init_time = time.time()
            self.metadata.init_config = copy.deepcopy(config or {})

            elapsed = self.metadata.init_time - start

            log_msg = f"[InstancePool] Initialized {self.primitive_id} in {elapsed:.2f}s"
            logger.info(log_msg)
            print(log_msg, flush=True)  # Force output to stdout

            return {
                "success": True,
                "message": "Initialized successfully",
                "elapsed": elapsed
            }

        except Exception as e:
            logger.error(f"[InstancePool] Failed to initialize {self.primitive_id}: {e}", exc_info=True)
            self.cleanup()
            raise

    def execute(self, params: dict) -> dict:
        """Execute a primitive with supplied parameters, including framework routing metadata."""
        if not self.metadata.initialized:
            raise RuntimeError(f"Primitive {self.primitive_id} not initialized")

        self.metadata.last_used = time.time()
        self.metadata.use_count += 1

        try:
            # Prefer to execute_wrapper (New Original)
            if hasattr(self.instance, 'execute_wrapper'):
                # execute_wrapper expects JSON string or dictionary
                # params may contain internal parameters such as port mapping and direct transtask
                import json
                if isinstance(params, dict):
                    result = self.instance.execute_wrapper(json.dumps(params))
                else:
                    result = self.instance.execute_wrapper(params)
            else:
                # Old primitive: Transfer after removal of internal parameters
                clean_params = {k: v for k, v in params.items() if not k.startswith('__')}

                # Check signature of execute method in primitive
                import inspect
                sig = inspect.signature(self.instance.execute)

                # If the execute method accepts only self (no other parameters), self.params is required
                # 'Cause old primitive accesss parameters through self.params
                if len(sig.parameters) == 0:
                    # execute(self) - Old primitive implementation
                    # Ensures that Params Properties exist
                    if not hasattr(self.instance, 'params'):
                        self.instance.params = {}
                    self.instance.params = clean_params
                    result = self.instance.execute()
                else:
                    # execute(self, params) - New Original
                    result = self.instance.execute(clean_params)

            # Automatically convert PrimitiveResult as a dictionary
            if result is not None and hasattr(result, 'to_dict'):
                return result.to_dict()

            return result
        except Exception as e:
            logger.error(f"[InstancePool] Execute failed for {self.primitive_id}: {e}")
            raise

    def health_check(self) -> bool:
        """
        Health screening

        Returns:
            True: example health, False: example invalid
        """
        if not self.metadata.initialized:
            return False

        try:
            # If the primitive achieves the health_check method, call it.
            if hasattr(self.instance, 'health_check'):
                result = self.instance.health_check()
                if not result:
                    logger.warning(f"[InstancePool] Health check failed for {self.primitive_id}")
                return result

            # Default that the example is healthy
            return True

        except Exception as e:
            logger.warning(f"[InstancePool] Health check error for {self.primitive_id}: {e}")
            return False

    def cleanup(self):
        """Cleaning up resources"""
        if self.instance:
            try:
                if hasattr(self.instance, 'cleanup'):
                    logger.info(f"[InstancePool] Calling cleanup() for {self.primitive_id}")
                    self.instance.cleanup()
                else:
                    logger.debug(f"[InstancePool] {self.primitive_id} has no cleanup() method")
            except Exception as e:
                logger.error(f"[InstancePool] Cleanup failed for {self.primitive_id}: {e}")
            finally:
                if hasattr(self.instance, 'close_resources'):
                    try:
                        self.instance.close_resources()
                    except Exception as e:
                        logger.error(f"[InstancePool] Resource cleanup failed for {self.primitive_id}: {e}")

        self.instance = None
        self.metadata.initialized = False

    @property
    def primitive(self):
        """Return the underlying primitive for native attribute injection.

        The C++ runtime uses this property to install execution attributes such as
        _session_id and _step_id on the actual user instance."""
        return self.instance

    def get_metadata(self) -> dict:
        """Get instance metadata"""
        return {
            "primitive_id": self.metadata.primitive_id,
            "initialized": self.metadata.initialized,
            "init_time": self.metadata.init_time,
            "last_used": self.metadata.last_used,
            "use_count": self.metadata.use_count,
            "idle_seconds": time.time() - self.metadata.last_used if self.metadata.last_used > 0 else 0,
            "init_config": self.metadata.init_config
        }


class PrimitiveInstancePool:
    """
    _Other Organiser

    Manage initialized examples of primitive, supporting:
    - instance reuse
    - Health screening
    - Automatic clean-up.
    - Life cycle management
    """

    def __init__(self):
        self._instances: Dict[str, PrimitiveInstance] = {}
        self._lock = threading.Lock()
        logger.info("[InstancePool] Primitive instance pool created")

    def get_or_create(
        self,
        primitive_id: str,
        init_config: dict = None,
        force_reinit: bool = False
    ) -> PrimitiveInstance:
        """Return a cached instance or initialize one.

        primitive_id selects the implementation; init_config supplies initialization
        parameters. force_reinit replaces an existing instance."""
        with self._lock:
            # One owner thread executes each Worker. Reconfigure sequentially after
            # disposing the old resource; never silently reuse another model/device.
            if primitive_id in self._instances:
                instance = self._instances[primitive_id]
                requested_config = instance.metadata.init_config if init_config is None else init_config
                if (not force_reinit and instance.metadata.init_config == requested_config
                        and instance.health_check()):
                    logger.debug(f"[InstancePool] Reusing instance: {primitive_id}")
                    return instance
                instance.cleanup()
                del self._instances[primitive_id]

            # _Other Organiser
            logger.info(f"[InstancePool] Creating new instance: {primitive_id}")
            instance = self._create_instance(primitive_id, init_config)
            self._instances[primitive_id] = instance
            return instance

    def _create_instance(self, primitive_id: str, init_config: dict) -> PrimitiveInstance:
        """Create and initialize an instance for primitive_id using init_config."""
        # Import Module
        module_name = primitive_id.replace('.', '_')
        if primitive_id == 'R2R.Core.TaskService':
            module_name = 'r2r.task_service'
        try:
            mod = importlib.import_module(module_name) if primitive_id == "R2R.Core.TaskService" else load_primitive_module(primitive_id)
        except ImportError as e:
            logger.error(f"[InstancePool] Failed to import module {module_name}: {e}")
            raise

        # Get primitive class
        if primitive_id != 'R2R.Core.TaskService' and not hasattr(mod, 'UserPrimitive'):
            raise AttributeError(f"Module {module_name} has no 'UserPrimitive' class")

        primitive_class = mod.TaskService if primitive_id == 'R2R.Core.TaskService' else mod.UserPrimitive

        # Reject malformed declarations and module/ID mismatches before user init.
        spec = getattr(primitive_class, '__r2r_spec__', None)
        if "@" in primitive_id and spec is None:
            raise ValueError("versioned primitive requires a complete declaration")
        if spec is not None:
            from r2r.spec_validation import require_valid_spec
            require_valid_spec(spec, primitive_id)

        # Create instance wrapper
        instance = PrimitiveInstance(primitive_id, primitive_class)

        # Initialize
        instance.init(init_config)

        return instance

    def remove(self, primitive_id: str) -> bool:
        """
        Remove specified instance

        Args:
            primitive_id: Original Language Marker

        Returns:
            Successfully removed
        """
        with self._lock:
            if primitive_id in self._instances:
                logger.info(f"[InstancePool] Removing instance: {primitive_id}")
                self._instances[primitive_id].cleanup()
                del self._instances[primitive_id]
                return True
            return False

    def cleanup_all(self):
        """Clear All Instances"""
        with self._lock:
            logger.info(f"[InstancePool] Cleaning up all instances ({len(self._instances)} total)")
            for primitive_id, instance in list(self._instances.items()):
                try:
                    instance.cleanup()
                except Exception as e:
                    logger.error(f"[InstancePool] Failed to cleanup {primitive_id}: {e}")
            self._instances.clear()

    def cleanup_idle(self, idle_timeout_seconds: float) -> int:
        """
        Clear empty instance

        Args:
            idle_timeout_seconds: free timeout (sec)

        Returns:
            Number of cases cleared
        """
        with self._lock:
            now = time.time()
            to_remove = []

            for primitive_id, instance in self._instances.items():
                if instance.metadata.last_used > 0:
                    idle_time = now - instance.metadata.last_used
                    if idle_time > idle_timeout_seconds:
                        logger.info(f"[InstancePool] Instance {primitive_id} idle for {idle_time:.1f}s, cleaning up")
                        to_remove.append(primitive_id)

            for primitive_id in to_remove:
                self._instances[primitive_id].cleanup()
                del self._instances[primitive_id]

            if to_remove:
                logger.info(f"[InstancePool] Cleaned up {len(to_remove)} idle instances")

            return len(to_remove)

    def get_stats(self) -> dict:
        """Get statistical information on the case pool"""
        with self._lock:
            instances = []
            for primitive_id, instance in self._instances.items():
                instances.append(instance.get_metadata())

            return {
                "total_instances": len(self._instances),
                "instances": instances
            }

    def has_instance(self, primitive_id: str) -> bool:
        """Check if there is a specified instance"""
        with self._lock:
            return primitive_id in self._instances


# Global case pool (Worker process level)
_global_instance_pool: Optional[PrimitiveInstancePool] = None


def get_global_instance_pool() -> PrimitiveInstancePool:
    """Get a global case pool (single cases)"""
    global _global_instance_pool
    if _global_instance_pool is None:
        _global_instance_pool = PrimitiveInstancePool()
    return _global_instance_pool


def cleanup_global_instance_pool():
    """Clear global case pool"""
    global _global_instance_pool
    if _global_instance_pool is not None:
        _global_instance_pool.cleanup_all()
        _global_instance_pool = None
