import json
import threading
import sys
import time
from datetime import datetime
from enum import Enum
from pathlib import Path
from .core import PrimitiveContext, OutputTunnel, InputTunnel, _current_context
from .spec_validation import require_valid_spec
from .primitive_result import PrimitiveResult

# Import Worker Stream Support
try:
    from .worker_stream import (
        is_worker_mode, get_worker_context,
        WorkerOutputStream, WorkerInputStream
    )
    _worker_stream_available = True
except ImportError:
    _worker_stream_available = False
    def is_worker_mode():
        return False
    def get_worker_context():
        return None


class LogLevel(Enum):
    """Primitive log severity."""
    DEBUG = 0
    INFO = 1
    WARNING = 2
    ERROR = 3
    CRITICAL = 4


class PrimitiveLogger:
    """Structured primitive logging with level filtering and execution context.

    Output can be sent to a file, the console, and the Worker's remote log sink.
    """

    def __init__(self, primitive_name: str, step_id: str = None, log_file: str = None, min_level: LogLevel = LogLevel.INFO):
        self.primitive_name = primitive_name
        self.step_id = step_id or "unknown"
        self.log_file = log_file
        self.min_level = min_level
        self._file_handle = None
        # Worker mode injects a remote log emitter through object_signal_router.
        # Outside Workers, logging uses local sinks only.
        self._remote_emitter = None

        # Open Log File
        if self.log_file:
            try:
                self._file_handle = open(self.log_file, 'a', buffering=1)
            except Exception as e:
                print(f"[Logger] Failed to open log file '{self.log_file}': {e}", file=sys.stderr, flush=True)

    def _format_message(self, level: LogLevel, message: str, **kwargs) -> str:
        """Build a JSON log record with execution context."""
        timestamp = datetime.now().isoformat()

        log_entry = {
            "timestamp": timestamp,
            "level": level.name,
            "primitive": self.primitive_name,
            "step_id": self.step_id,
            "message": message
        }

        # Add additional context information
        if kwargs:
            log_entry["context"] = kwargs

        return json.dumps(log_entry, ensure_ascii=False)

    def _write_log(self, level: LogLevel, message: str, **kwargs):
        """Write one record to the configured log sinks."""
        if level.value < self.min_level.value:
            return

        formatted = self._format_message(level, message, **kwargs)

        # Writing Console (Colour)
        color_codes = {
            LogLevel.DEBUG: "\033[36m",      # Cyan
            LogLevel.INFO: "\033[32m",       # Green
            LogLevel.WARNING: "\033[33m",    # Yellow
            LogLevel.ERROR: "\033[31m",      # Red
            LogLevel.CRITICAL: "\033[35m"    # Magenta
        }
        reset_code = "\033[0m"

        prefix = f"[{self.primitive_name}]"
        console_msg = f"{color_codes.get(level, '')}{prefix} {level.name}: {message}{reset_code}"
        print(console_msg, flush=True)

        # Forward records to the Worker log channel when an emitter is installed.
        # Logging failures must not interrupt primitive execution.
        if self._remote_emitter is not None:
            try:
                self._remote_emitter(level.name, self.primitive_name, message)
            except Exception:
                pass

        # Writing to file (JSON format)
        if self._file_handle:
            try:
                self._file_handle.write(formatted + '\n')
            except Exception as e:
                print(f"[Logger] Failed to write to log file: {e}", file=sys.stderr, flush=True)

    def debug(self, message: str, **kwargs):
        """Log at DEBUG level."""
        self._write_log(LogLevel.DEBUG, message, **kwargs)

    def info(self, message: str, **kwargs):
        """Log at INFO level."""
        self._write_log(LogLevel.INFO, message, **kwargs)

    def warning(self, message: str, **kwargs):
        """Log at WARNING level."""
        self._write_log(LogLevel.WARNING, message, **kwargs)

    def warn(self, message: str, **kwargs):
        """Alias for warning()."""
        self.warning(message, **kwargs)

    def error(self, message: str, **kwargs):
        """Log at ERROR level."""
        self._write_log(LogLevel.ERROR, message, **kwargs)

    def critical(self, message: str, **kwargs):
        """Log at CRITICAL level."""
        self._write_log(LogLevel.CRITICAL, message, **kwargs)

    def log(self, level: LogLevel, message: str, **kwargs):
        """Log at the supplied severity."""
        self._write_log(level, message, **kwargs)

    def close(self):
        """Close the log file, if open."""
        if self._file_handle:
            try:
                self._file_handle.close()
            except:
                pass
            self._file_handle = None

    def __del__(self):
        self.close()


class R2RPrimitiveBase:
    """Base class for Python primitives and their runtime lifecycle."""
    def __init__(self):
        # The native adapter installs this attribute after instance creation.
        self._cpp_context = None

    @property
    def package_dir(self) -> Path:
        """Directory containing the module that defines this primitive.

        For a single-file primitive, this is the configured primitive directory.
        For a package primitive, it is the package directory containing __init__.py.
        Resolve bundled models, configuration, and assets relative to this property;
        the Worker working directory can differ from the primitive directory."""
        mod = sys.modules.get(self.__class__.__module__)
        mod_file = getattr(mod, "__file__", None)
        if not mod_file:
            # Very few cases (e.g. interactively defined categories without __file__): Fall back to cwd and report to the police.
            return Path.cwd()
        return Path(mod_file).resolve().parent

    def asset_path(self, *parts) -> Path:
        """Return an absolute pathlib.Path below package_dir.

        For example, asset_path('assets', 'model.bin') locates a bundled model.
        The caller decides whether to check that the path exists."""
        return self.package_dir.joinpath(*parts)

    def create_resource_manager(self, *, max_entries=2, budget=None, cancelled=None):
        """Create an instance-owned manager, closed by the Worker after cleanup().

        Call in init() or once at resident-service startup, not on every request.
        Use scoped leases for each operation. See r2r.resources for loaders.
        """
        from .resources import ResourceManager
        if cancelled is None:
            from .core import is_cancelled
            cancelled = is_cancelled
        package_dir = getattr(self, "package_dir", None)
        if package_dir is None:
            from pathlib import Path
            module = sys.modules.get(self.__class__.__module__)
            package_dir = Path(module.__file__).resolve().parent
        manager = ResourceManager(package_dir, max_entries=max_entries,
                                  budget=budget, cancelled=cancelled)
        if not hasattr(self, "_resource_managers"):
            self._resource_managers = []
        self._resource_managers.append(manager)
        return manager

    def memory(self, key='default', *, shared=None, **limits):
        """Open private session/step history, or explicitly share a session namespace."""
        from .memory import MemoryClient
        session = getattr(self, '_session_id', '')
        step = getattr(self, '_step_id', '')
        if not session or (shared is None and not step):
            raise ValueError('primitive memory requires a managed session; use MemoryClient for offline callers')
        if shared is not None and (not isinstance(shared, str) or not shared or '/' in shared):
            raise ValueError('shared must be a nonempty namespace segment without /')
        namespace = 'session/' + session + ('/shared/' + shared if shared is not None else '/step/' + step)
        return MemoryClient().conversation(namespace, key, **limits)

    def acquire_resource(self, field, *, manager):
        """Acquire a configured resource package using a primitive-owned loader.

        Declare field as a string in config_schema; bind it using StepClient.
        Hold the returned lease while the value is used, release in teardown().
        """
        from .resources import ResourceSpec
        reference = getattr(self, 'config', {}).get(field)
        return manager.acquire(ResourceSpec.from_reference(reference))

    def close_resources(self):
        """Close every instance-owned manager, including after user cleanup fails."""
        from .resources import ResourceCleanupError
        managers = getattr(self, "_resource_managers", [])
        self._resource_managers = []
        errors = []
        for manager in reversed(managers):
            try:
                manager.close()
            except Exception as exc:
                errors.append(exc)
        if errors:
            raise ResourceCleanupError("failed to close instance resources") from errors[0]

    def configure(self, config):
        """Optional initialization hook, called before setup() with validated config.

        Declare config_schema in the primitive spec. The framework stores the
        applied values in self.config. External changes are staged until restart.
        Do not open hardware here; acquire it in setup() and release in teardown().
        """
        pass

    def acquire_exclusive_device(self, device_id):
        """Hold a node/user-local device lease until managed teardown succeeds.

        Use the same stable physical ID across primitives/tasks. This advisory
        lock coordinates cooperating R2R owners; it is not a controller fence.
        """
        from .device_lease import DeviceLease
        lease = DeviceLease(device_id)
        if not hasattr(self, '_exclusive_device_leases'):
            self._exclusive_device_leases = []
        self._exclusive_device_leases.append(lease)
        return lease

    def _release_exclusive_devices(self):
        leases = getattr(self, '_exclusive_device_leases', [])
        for lease in reversed(leases):
            lease.close()
        self._exclusive_device_leases = []

    def report_status(self, *, healthy=True, details=None):
        """Publish local health details for step_get, including from capture threads."""
        if type(healthy) is not bool or (details is not None and not isinstance(details, dict)):
            raise ValueError('health needs a boolean and object details')
        from .operations import clone
        lifecycle = getattr(self, '_step_lifecycle', None)
        if lifecycle is not None:
            with lifecycle.lock:
                lifecycle.health = dict(healthy=healthy, details=clone(details or {}), updated_at_ms=int(time.time() * 1000))

    def _map_replica_stage(self, stage_name, streams):
        """Create a local stage iterator or hand off to an installed router."""
        router = getattr(self, "_replica_stage_router", None)
        if router is not None:
            return router.map(stage_name, streams)
        params = getattr(self, "params", {})
        if params.get("__replica_stage_only") or params.get("__replica_stage_enabled"):
            raise RuntimeError("replica-stage transport is not initialized for this Worker")
        stages = getattr(type(self), "__r2r_replica_stages__", {})
        declaration = stages.get(stage_name)
        if declaration is None:
            raise ValueError("primitive does not declare replica stage: " + str(stage_name))
        from .replica_stage_runtime import LocalStageMap
        return LocalStageMap(self, getattr(self, stage_name), declaration, streams)

    def initialize_replica_stage(self, stage_name, context):
        """Run only the declared setup for a remote compute stage.

        The Worker calls this instead of setup() for stage-only replicas.
        ``context`` is a plain mapping containing the stage and replica identity.
        """
        stages = getattr(type(self), "__r2r_replica_stages__", {})
        declaration = stages.get(stage_name)
        if declaration is None:
            raise ValueError("primitive does not declare replica stage: " + str(stage_name))
        if not isinstance(context, dict):
            raise TypeError("replica stage context must be a dictionary")
        self._active_replica_stage = stage_name
        self._replica_stage_initialized = True
        hook_name = declaration.get("setup")
        try:
            if hook_name:
                getattr(self, hook_name)(context)
            else:
                self.setup_replica_stage(stage_name, context)
        except BaseException as setup_error:
            # A failed setup may have acquired some resources; run its paired
            # teardown before releasing framework-owned resource managers.
            try:
                self.release_replica_stage(stage_name, context)
            except BaseException as cleanup_error:
                self._lifecycle_cleanup_failed = True
                raise setup_error from cleanup_error
            raise

    def release_replica_stage(self, stage_name, context):
        """Run stage cleanup and release resources owned by this Worker instance."""
        if not getattr(self, "_replica_stage_initialized", False):
            return
        stages = getattr(type(self), "__r2r_replica_stages__", {})
        declaration = stages.get(stage_name)
        if declaration is None:
            raise ValueError("primitive does not declare replica stage: " + str(stage_name))
        self._replica_stage_initialized = False
        hook_name = declaration.get("teardown")
        error = None
        try:
            if hook_name:
                getattr(self, hook_name)(context)
            else:
                self.teardown_replica_stage(stage_name, context)
        except BaseException as exc:
            error = exc
        try:
            self.close_resources()
            self._release_exclusive_devices()
        except BaseException as exc:
            if error is None:
                error = exc
        if error is not None:
            raise error

    def setup_replica_stage(self, stage_name, context):
        """Initialize resources used only by one remotely executed stage.

        This hook is intentionally separate from setup(): a stage replica must
        not acquire unrelated camera, actuator, or business-stream resources.
        Most stages should name a narrower setup method in @replica_stage.
        """
        pass

    def teardown_replica_stage(self, stage_name, context):
        """Release stage-only resources after its remote worker stops."""
        pass

    def setup(self):
        """Optional handler startup, once before a finite call or service loop.

        Read loading options from self.params. teardown() also runs if setup()
        fails, so cleanup must accept partially initialized state.
        """
        pass

    def teardown(self):
        """Optional handler cleanup after the call/service loop has returned."""
        pass

    def handle(self, payload, context):
        """Implement one finite call or shared request; return data or context.result()."""
        raise NotImplementedError("Implement handle(payload, context) or execute()")

    def serve(self, request, context):
        """Optional ONE-request interface. Override to opt into shared services.

        Return a business dictionary or context.result(). The framework owns
        the resident loop, queue, identity, cancellation and result transport.
        """
        raise NotImplementedError("This primitive does not support services")

    def arbitrate(self, event, context):
        """Optional Task decision interface; v1 decisions or opt-in v2 drafts.

        Rules, state machines and models use the same interface. Context is a
        detached scheduler snapshot. The scheduler owns switching and recovery.
        """
        raise NotImplementedError("This primitive does not support arbitration")

    def execute_once(self):
        """Run setup, one serve/legacy handle call, then teardown.

        Explicit execute() implementations can delegate here to reuse their
        service implementation with the same lifecycle and result semantics.
        """
        from .invocation import run_handler
        return run_handler(self, finite=True)

    def execute(self):
        """Dispatch serve()/legacy handle once or serve on a framework channel.

        Existing execute() implementations retain their original lifecycle.
        """
        from .invocation import run_handler
        return run_handler(self)

    # --- internal call hook (C++ Adapter will call it ) ---
    def execute_wrapper(self, params_json):
        if hasattr(self.__class__, '__r2r_spec__'):
            require_valid_spec(self.__class__.__r2r_spec__)

        # 1. parsing parameters and setting them as instance properties
        try:
            self.params = json.loads(params_json) if isinstance(params_json, str) else params_json
        except (json.JSONDecodeError, TypeError):
            self.params = {}

        # 1.1 extract port map (if available)
        # C++ is transmitted by special parameters: _port_mappings_
        self._port_mappings = {}
        if '__port_mappings__' in self.params:
            self._port_mappings = self.params['__port_mappings__']
            # Remove internal parameters from params
            del self.params['__port_mappings__']

        # The extract consumer enters a path chart for the upstream blob port.
        # C++ Pass4 recorded "consumer input port -> {from_step, from_port}" in __blob_routes.
        # Scheduler resolves (from_step, from_port) to __blob_input_indices.
        # No cross-upstream source_port-only fallback for mapped inputs.
        self._blob_routes = {}
        if '__blob_routes' in self.params:
            self._blob_routes = self.params['__blob_routes']
            del self.params['__blob_routes']

        self._blob_input_indices = self.params.pop('__blob_input_indices', {})
        # 2. Initialize context and mount to global
        ctx = PrimitiveContext(params_json, self)
        _current_context.ctx = ctx

        # 3. Injecting Signal Router (in Worker mode)
        # 3.1 extracts and validates spec (required fields for strict verification)
        if hasattr(self.__class__, '__r2r_spec__'):
            spec = self.__class__.__r2r_spec__

            # Extract emits declaration
            self._declared_emits = {}
            if 'emits' in spec and isinstance(spec['emits'], list):
                for emit_spec in spec['emits']:
                    if isinstance(emit_spec, dict) and 'name' in emit_spec:
                        self._declared_emits[emit_spec['name']] = emit_spec

            # System signal automatically contains (does not need to be declared in spec)
            # All primitive defaults to send a system signal
            system_emits = ['__success__', '__failure__', '__start__', '__progress__']
            for sys_signal in system_emits:
                if sys_signal not in self._declared_emits:
                    self._declared_emits[sys_signal] = {'name': sys_signal, 'summary': 'System signal'}

            # Collect declared wait ports.
            self._declared_waits = {}
            if 'waits' in spec and isinstance(spec['waits'], list):
                for wait_spec in spec['waits']:
                    if isinstance(wait_spec, dict) and 'name' in wait_spec:
                        self._declared_waits[wait_spec['name']] = wait_spec

            # System signals can also be awaited.
            for sys_signal in system_emits:
                if sys_signal not in self._declared_waits:
                    self._declared_waits[sys_signal] = {'name': sys_signal, 'summary': 'System signal'}

        # 3.2 Initialization enhancements Logger
        primitive_name = self.__class__.__name__
        step_id = getattr(self, '_step_id', 'unknown')
        log_file = self.params.get('log_file', None)  # Support the specification of log files from parameters
        log_level_str = self.params.get('log_level', 'INFO')  # Support the specification of log levels from parameters

        # Parsing log level
        log_level = LogLevel.INFO
        try:
            log_level = LogLevel[log_level_str.upper()]
        except (KeyError, AttributeError):
            pass

        self.logger = PrimitiveLogger(primitive_name, step_id, log_file, log_level)

        if hasattr(self, '_inject_signal_router'):
            self._inject_signal_router()

        try:
            # 4. executes user logic (no transfer parameters)
            from .invocation import supports_service, supports_arbitration, run_handler
            if ('processing' in self.params.get('__replica_policy', {}).get('scheduling', {}).get('stream', {}) or
                    (self.params.get('__requires_arbitrate') and supports_arbitration(self)) or
                    (supports_service(self) and
                    (self.params.get('channel') in ('task_services', 'task_goal')
                     or self.params.get('__operation_service') is True))):
                # Service promotion must work even with an explicit execute().
                result = run_handler(self)
            elif self.params.get('__requires_serve'):
                raise ValueError('task services require serve(request, context)')
            else:
                from .request_contract import request_payload
                self.params.update(request_payload(getattr(type(self), '__r2r_spec__', {}), self.params, finite=True))
                result = self.execute()

            # 5. automatically converts PrimitiveResult to a dictionary
            if isinstance(result, PrimitiveResult):
                return result.to_dict()

            return result
        finally:
            # 6. Clearing Resources
            ctx.close_all()
            # Stop topic threads and close native subscribers before Worker reuse.
            # Worker is reused, which leaks to the next step if it is not clear. Method by worker_stream.install()
            # Injection, single process / does not exist below the injection path and is therefore guarded by hasattr.
            if hasattr(self, '_cleanup_pubsub'):
                try:
                    self._cleanup_pubsub()
                except Exception:
                    pass
            if hasattr(_current_context, 'ctx'):
                del _current_context.ctx

    def create_result(self, success=True, message="OK"):
        return PrimitiveResult(success, message)

    def create_stopped_result(self, *, evidence=None, message="Stopped"):
        """Return only after the controlled action is confirmed stopped.

        Poll r2r.is_cancelled(), request hardware stop, then wait for its stop
        acknowledgment before calling this method. A cancel flag is not proof.
        """
        from .cancellation import stop_receipt
        receipt = stop_receipt(self.params.get('__activation'), evidence=evidence,
                               grants=self.params.get('__device_grants'))
        return self.create_result(False, message).add_data('stop_receipt', receipt)

    @property
    def device_grants(self):
        """Current invocation's authority grants, to pass to a fencing controller."""
        from .cancellation import validate_device_grants
        grants = self.params.get('__device_grants')
        if grants is None:
            return []
        return validate_device_grants(grants, self.params['__activation']['activation_id'])

    def create_device_result(self, *, evidence=None, message="Completed"):
        """Normal completion after the controller confirms the action stopped."""
        return self.create_stopped_result(evidence=evidence, message=message).set_status(True)

    # --- Context and Data Access API--

    def get_blob(self, index=None, port=None):
        # A single process is backlined (disused). Multi-process Worker has this method worker_stream.install()
        # Covers two addresses in support of index/port (blob by port route).
        # Not port= parameter TypeError; _cpp_context of a single process path does not support port-based extraction.
        if not self._has_context(): return None
        try:
            getter = getattr(self._cpp_context, "get_blob", None)
            if getter: return getter()
        except Exception: return None
        return None

    def get_blob_msg(self, index=None, port=None):
        """Decode an input blob as its declared message type; available inside Workers."""
        raise RuntimeError("get_blob_msg() 仅在 Worker 进程内可用")

    def get_blobs(self):
        if self._has_context() and hasattr(self._cpp_context, "get_blobs"):
            return self._cpp_context.get_blobs()
        return []

    def get_output_stream(self, port_name):
        """Open an output stream by its task port name."""
        # Use agent in Worker mode
        if is_worker_mode():
            ctx = get_worker_context()
            if ctx and port_name in ctx.output_streams:
                return WorkerOutputStream(port_name, ctx)
            else:
                print(f"⚠️ Output stream '{port_name}' not available in worker context")
                return None

        # Use C++ binding in normal mode
        try:
            return OutputTunnel(port_name)
        except Exception as e:
            print(f"⚠️ Failed to open output stream '{port_name}': {e}")
            return None

    def get_input_stream(self, port_name):
        """Open an input stream by its task port name."""
        # Use agent in Worker mode
        if is_worker_mode():
            ctx = get_worker_context()
            if ctx and port_name in ctx.input_streams:
                return WorkerInputStream(port_name, ctx)
            else:
                print(f"⚠️ Input stream '{port_name}' not available in worker context")
                return None

        # Use C++ binding in normal mode
        try:
            return InputTunnel(port_name)
        except Exception as e:
            print(f"⚠️ Failed to open input stream '{port_name}': {e}")
            return None

    # --- Signal API--

    def emit_signal(self, port_or_signal: str, data: dict = None):
        """Emit a declared local signal port with a small JSON payload.

        Task emits mappings add session-scoped aliases in the scheduler. An
        unmapped declared port remains available as step_id.port. Business
        condition ports are emitted explicitly, never by execute() success.
        """
        if not hasattr(self, '_signal_router') or self._signal_router is None:
            print(f"⚠️ Signal router not available, signal '{port_or_signal}' not emitted", flush=True)
            return

        # System signal (__ prefix) sent directly.
        is_system_signal = port_or_signal.startswith("__")

        if not is_system_signal and hasattr(self, '_declared_emits'):
            if port_or_signal not in self._declared_emits and '*' not in self._declared_emits:
                raise RuntimeError(f"Signal '{port_or_signal}' not declared in spec.emits")
        # Emit the declared local port. Task aliases are scoped and expanded by
        # the scheduler; an unmapped port remains addressable as step.port.
        signal_name = port_or_signal

        # Call the C++ signal router to signal.
        try:
            self._signal_router.emit_signal(
                self._session_id,
                self._step_id,
                signal_name,
                data or {}
            )
            self.logger.debug(f"Emitted signal '{signal_name}': {data}")
        except Exception as e:
            self.logger.error(f"Failed to emit signal '{signal_name}': {e}")
            raise

    def wait_signal(self, port_or_signal: str, timeout_ms: int = None) -> dict:
        """Wait for a signal or a declared wait port.

        A port declared in spec.waits resolves through the task's signal mapping.
        Other names use the legacy direct-signal path. timeout_ms is in milliseconds;
        None waits indefinitely. The return value is the signal payload, or None on
        a runtime timeout. Invalid declarations or missing mappings raise RuntimeError."""
        # System signal (__ prefix) waiting
        is_system_signal = port_or_signal.startswith("__")

        # Whether it's port mode or direct mode
        is_port_mode = False
        if not is_system_signal and hasattr(self, '_declared_waits'):
            is_port_mode = port_or_signal in self._declared_waits

        signal_name = port_or_signal

        if is_port_mode:
            # Port Mode: Find Map
            if not hasattr(self, '_port_mappings') or 'signals' not in self._port_mappings:
                raise RuntimeError(
                    f"Port '{port_or_signal}' is declared in spec.waits, but no port mapping configured. "
                    f"Add 'signals: {{{port_or_signal}: \"signal_name\"}}' to task configuration"
                )

            signal_name = self._port_mappings['signals'].get(port_or_signal)
            if signal_name is None:
                raise RuntimeError(
                    f"Port '{port_or_signal}' not mapped in task configuration. "
                    f"Add 'signals: {{{port_or_signal}: \"signal_name\"}}' to task config"
                )
            self.logger.debug(f"wait_signal('{port_or_signal}') → waiting for signal '{signal_name}'")
        else:
            # Direct mode: Validation of signal name (reverse compatibility or system signal)
            if not is_system_signal and hasattr(self, '_declared_waits'):
                # Support wildcard "*" - allows waiting for any signal
                if port_or_signal not in self._declared_waits and '*' not in self._declared_waits:
                    raise RuntimeError(
                        f"Signal '{port_or_signal}' not declared in spec.waits. "
                        f"Declared waits: {list(self._declared_waits.keys())}"
                    )

        self.logger.debug(f"Waiting for signal '{signal_name}'...")
        result = self._signal_waiter.wait_signal(signal_name, timeout_ms)

        # If returned to None, indicating timeout or non-achievement
        if result is None:
            raise TimeoutError(f"Timeout waiting for signal '{signal_name}'")

        from_step = result['metadata'].get('from_step', 'unknown')
        self.logger.debug(f"Received signal '{signal_name}' from {from_step}")

        return result

    def wait_signal_async(self, signal_name: str) -> dict:
        """Check for a declared signal without blocking.

        Return a dictionary containing data and metadata when a signal is available,
        or None otherwise. Undeclared signal names raise RuntimeError."""
        if not hasattr(self, '_signal_waiter') or self._signal_waiter is None:
            raise RuntimeError("Signal waiter not initialized")

        # Verify if the signal is declared in spec.waits
        if hasattr(self, '_declared_waits'):
            # Support wildcard "*" - allows waiting for any signal
            if signal_name not in self._declared_waits and '*' not in self._declared_waits:
                raise RuntimeError(
                    f"Signal '{signal_name}' not declared in spec.waits. "
                    f"Declared signals: {list(self._declared_waits.keys())}"
                )

        # Timeout with 0ms to achieve non-block check
        result = self._signal_waiter.wait_signal(signal_name, 0)

        if result is None:
            # Signal not reached.
            return None

        from_step = result['metadata'].get('from_step', 'unknown')
        self.logger.debug(f"Received signal '{signal_name}' from {from_step} (async)")

        return result

    # - Abandoned: wait_any_signal / wait_all_signals --
    #    Worker side signal waiter only provides wait_signal, without a any/all combination to achieve,
    #    Call attributeError. Multiple signal waiting:
    #      - AND (All etc.): in order of wait_signal each; or by task configuration
    #        signals: {start: {and: [...]}} allows the scheduler to meet the conditions before startup.
    #      - OR (any of them): Cycle wait_signal_async signals, return when hit.
    def wait_any_signal(self, signal_names: list, timeout_ms: int = None) -> tuple:
        """Deprecated in Workers: poll wait_signal_async() for each signal to implement OR."""
        raise NotImplementedError(
            "wait_any_signal 已废弃：Worker 侧无 any 实现。"
            "请循环 wait_signal_async(name) 自行实现 OR 等待。")

    def wait_all_signals(self, signal_names: list, timeout_ms: int = None) -> dict:
        """Deprecated in Workers: wait for each signal or declare an AND signal dependency."""
        raise NotImplementedError(
            "wait_all_signals 已废弃：Worker 侧无 all 实现。"
            "请依次 wait_signal 每个信号，或在任务配置用 signals:{start:{and:[...]}}。")

    # -- Abandoned: Reverted signal listening --
    #    This set of APIs (listen_signal / on_pause / on_resume / on_cancer) does not happen
    #    Driver: Worker does not run the cycle of events while executing the primitive, and the return to registration will never be triggered.
    #    Please change to a round of questions: wait_signal (stopping) or wait_signal_async (non-blocking inspection).
    def listen_signal(self, signal_name: str, callback):
        """Deprecated in Workers: poll wait_signal() or wait_signal_async() instead."""
        raise NotImplementedError(
            "listen_signal 已废弃：回调无驱动者，永远不会触发。"
            "请用 wait_signal(阻塞) 或 wait_signal_async(非阻塞轮询) 替代。")

    # Topic publication and subscription.
    #
    # Fundamental difference with signals/streams: no pre-declaration of connection in tasks.yaml 's DAG.
    # It is operated under any topic name and is received by any number of undeclared subscribers (overlined).
    # Realization of worker_stream.install() injections into the Worker process and coverage of the following ranking methods;
    # Call a friendly error when not injected (single process/ no Zenoh bridge). See the data communication document "free topic"
    # This post is part of our special coverage /.

    def operation_endpoint(self):
        """Keep your own execute/while; task operations supplies the private channel."""
        from .operations import OperationEndpoint
        return OperationEndpoint(self)

    def emit_task_event(self, source, data, *, event_id, event_type=None, correlation=None, timestamp_ms=None):
        """Submit a structured dynamic input to this Task's shared event source.

        Keep the same event_id when retransmitting a source event. Images/audio
        belong in Stream/Blob; data carries their references and final ASR text.
        """
        from .operations import clone, identifier
        source = identifier(source)
        identifier(event_id)
        if not isinstance(data, dict):
            raise ValueError('Task event data must be an object')
        event = dict(event_id=event_id, data=clone(data))
        if timestamp_ms is not None:
            if type(timestamp_ms) is not int or timestamp_ms <= 0:
                raise ValueError('event timestamp_ms must be a positive integer')
            event['timestamp_ms'] = timestamp_ms
        if event_type is not None:
            if not isinstance(event_type, str):
                raise ValueError('event_type must be string')
            event['type'] = event_type
        if correlation is not None:
            if not isinstance(correlation, dict):
                raise ValueError('correlation must be an object')
            event['correlation'] = clone(correlation)
        session = identifier(self._session_id)
        return self.publish('task_events/' + session + '/' + source, clone(event))

    def ros_bridge(self, endpoint="default", **options):
        """Open an optional ROS bridge client without importing ROS in the Worker."""
        from .ros import RosBridgeClient
        return RosBridgeClient(endpoint, session_id=self._session_id, step_id=self._step_id, **options)

    def advertise(self, topic: str, congestion_control: str = "drop"):
        """Declare transmit congestion policy before publishing: drop or block.

        block applies backpressure to the sender. Receiver queue limits still apply.
        The policy is fixed until the publisher is released at step completion.
        """
        raise RuntimeError("advertise() requires the Worker pub/sub implementation")

    def publish(self, topic: str, data, type: str = None):
        """Publish to a topic independently of task graph port bindings.

        Message objects use R2RM/CDR framing. With an explicit type, dictionaries are
        encoded as that message type and bytes/text are validated against it. Without
        a type, dictionaries and lists use JSON, bytes pass through, and text uses UTF-8.

        Args:
            topic: Topic name, for example "telemetry/pose".
            data: A message object, dictionary, list, bytes, or text.
            type: Optional message type, for example "geometry_msgs/msg/Twist"."""
        raise RuntimeError(
            "publish() 仅在 Worker 进程内可用（需 r2r_worker_zenoh 桥）。"
            "当前环境未注入 pub/sub 实现。")

    def subscribe(self, topic: str, callback, type: str = None, **queue_options):
        """Subscribe to a topic and invoke callback(data) on a background thread.

        Callbacks receive message objects for R2RM frames, decoded JSON values, or raw
        bytes. Keep callbacks short and synchronize access to shared primitive state.
        Subscriptions close with the step; unsubscribe(topic) also closes one explicitly.

        An explicit type checks incoming frames against the declared message type.
        Strict mode drops mismatches; warn mode logs them. queue_max_messages and
        queue_max_bytes set positive queue limits. overflow_policy selects
        "drop_oldest" (default), "drop_newest", or "latest" for slow consumers.
        Use a request or signal channel when delivery of every command is required."""
        raise RuntimeError(
            "subscribe() 仅在 Worker 进程内可用（需 r2r_worker_zenoh 桥）。"
            "当前环境未注入 pub/sub 实现。")

    def unsubscribe(self, topic: str):
        """Stop a topic callback thread and remove its subscription; return whether one existed."""
        raise RuntimeError(
            "unsubscribe() 仅在 Worker 进程内可用（需 r2r_worker_zenoh 桥）。"
            "当前环境未注入 pub/sub 实现。")

    # --- System Quick Signal Method ---
    #
    # System signal is really called __start__ / __success__ / __failure__ / __progress__, with C++
    # The scheduler is consistent (see desk_scheduler.cpp). These easy-to-discrete methods are __stard /
    # __succeeded and ** do not have the name of ** and can never wait down by system signal -- changed to real name.
    #
    # N.B.: __start / __access _ / __failure _ at step start/normal end/fail**
    # A ** is automatically sent out by the dispatcher, usually without a manual movement in the primitive.
    # Internal milestones are notified downstream in advance) and may overlap with automatic signals, with caution in their use.

    def emit_started(self, data: dict = None):
        """Emit __start__; the scheduler normally emits this lifecycle signal."""
        self.emit_signal("__start__", data or {})

    def emit_failed(self, error: str, data: dict = None):
        """Emit __failure__; the scheduler normally emits this when a step fails."""
        payload = data or {}
        payload["error"] = error
        self.emit_signal("__failure__", payload)

    def emit_succeeded(self, result: dict = None):
        """Emit __success__; the scheduler normally emits this when a step succeeds."""
        self.emit_signal("__success__", result or {})

    def emit_progress(self, data: dict = None):
        """Emit the __progress__ notification signal."""
        self.emit_signal("__progress__", data or {})

    # - Obstructed: the following signals do not correspond to the system on the C++ side, and calls are misreported due to non-declarations --
    #    Retains only references that are compatible with the old code and are not used in the new primitive.

    def emit_finished(self, data: dict = None):
        """Deprecated: return success from execute() to let the scheduler emit __success__."""
        self.emit_signal("__success__", data or {})

    def request_pause(self, reason: str = ""):
        """Deprecated: R2R has no __pause__ system signal."""
        raise NotImplementedError(
            "request_pause 已废弃：R2R 无 __pause__ 系统信号。"
            "如需暂停语义，请用自定义信号 + wait_signal 自行实现。")

    def request_resume(self, reason: str = ""):
        """Deprecated: R2R has no __resume__ system signal."""
        raise NotImplementedError(
            "request_resume 已废弃：R2R 无 __resume__ 系统信号。"
            "如需恢复语义，请用自定义信号 + wait_signal 自行实现。")

    # --- system signal login (disused) ---
    #    on_pause/on_resume/on_cancel relies on callback distribution, and turnback undriving, never triggers.
    #    Cancel r2r.is_cancelled(); for the rest, use wait_signal_async.

    def on_pause(self, callback):
        """Deprecated: this callback is never invoked; R2R has no pause signal."""
        raise NotImplementedError(
            "on_pause 已废弃：回调无驱动者且无 __pause__ 信号。")

    def on_resume(self, callback):
        """Deprecated: this callback is never invoked; R2R has no resume signal."""
        raise NotImplementedError(
            "on_resume 已废弃：回调无驱动者且无 __resume__ 信号。")

    def on_cancel(self, callback):
        """Deprecated: poll r2r.is_cancelled() in execution loops to handle cancellation."""
        raise NotImplementedError(
            "on_cancel 已废弃：回调无驱动者。取消请用 `while not r2r.is_cancelled():` 轮询。")

    # ---Auxiliary tools ---

    def _has_context(self):
        return hasattr(self, "_cpp_context") and self._cpp_context is not None

    def parse_params(self, params_json):
        try: return json.loads(params_json)
        except: return {}
