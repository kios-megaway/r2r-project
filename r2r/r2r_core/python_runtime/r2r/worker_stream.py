"""Worker-owned stream context for direct Zenoh publication and subscription."""

import os
import json
from typing import Dict, List, Optional


def is_worker_mode() -> bool:
    """Return whether execution is inside a Worker."""
    return _worker_context is not None


class WorkerStreamContext:
    """Stream configuration and session owned by a Worker process."""
    def __init__(self):
        self.session_id: str = ""
        self.step_id: str = ""
        self.output_streams: List[str] = []
        self.input_streams: List[str] = []
        self.stream_topics: Dict[str, str] = {}  # stream_id -> zenoh_topic

        # Zenoh session ( delay in initializing )
        self.zenoh_session = None
        self.publishers: Dict[str, any] = {}  # stream_id -> zenoh.Publisher
        self.subscribers: Dict[str, any] = {}  # stream_id -> zenoh.Subscriber
        self.input_buffers: Dict[str, List[bytes]] = {}  # stream_id -> [data]


# Global context of Worker
_worker_context: Optional[WorkerStreamContext] = None


def get_worker_context() -> Optional[WorkerStreamContext]:
    """Return the current Worker stream context."""
    return _worker_context


def set_worker_context(ctx: WorkerStreamContext):
    """Set the current Worker stream context."""
    global _worker_context
    _worker_context = ctx


def init_zenoh_session():
    """Initialize the Worker Zenoh session."""
    global _worker_context
    if _worker_context is None:
        return False

    if _worker_context.zenoh_session is not None:
        return True  # Initialized

    try:
        import zenoh

        # Read Zenoh configurations from environmental variables
        zenoh_config_json = os.environ.get("R2R_ZENOH_CONFIG", "{}")
        zenoh_config_dict = json.loads(zenoh_config_json)

        # Create Zenoh Configuration
        config = zenoh.Config()

        # Set Mode (default peer)
        mode = zenoh_config_dict.get("mode", "peer")
        if mode == "peer":
            config.insert_json5("mode", '"peer"')
        elif mode == "client":
            config.insert_json5("mode", '"client"')

        # Set Connection Endpoint
        if "connect" in zenoh_config_dict and "endpoints" in zenoh_config_dict["connect"]:
            endpoints = zenoh_config_dict["connect"]["endpoints"]
            config.insert_json5("connect/endpoints", json.dumps(endpoints))

        # Set up listening end
        if "listen" in zenoh_config_dict and "endpoints" in zenoh_config_dict["listen"]:
            endpoints = zenoh_config_dict["listen"]["endpoints"]
            config.insert_json5("listen/endpoints", json.dumps(endpoints))

        # Open Zenoh session
        _worker_context.zenoh_session = zenoh.open(config)

        print(f"[WorkerStream] Zenoh session initialized in Worker (PID={os.getpid()})", flush=True)
        return True

    except Exception as e:
        print(f"[WorkerStream] Failed to initialize Zenoh session: {e}", flush=True)
        import traceback
        traceback.print_exc()
        return False


class WorkerOutputStream:
    """Output stream that publishes directly through Zenoh."""

    def __init__(self, stream_id: str, context: WorkerStreamContext):
        self.stream_id = stream_id
        self.context = context
        self.publisher = None
        self._init_publisher()

    def _init_publisher(self):
        """Create the Zenoh publisher."""
        # Make sure Zenoh session is initialized.
        if self.context.zenoh_session is None:
            if not init_zenoh_session():
                print(f"[WorkerStream] Failed to init Zenoh for output stream {self.stream_id}", flush=True)
                return

        # Get topic
        topic = self.context.stream_topics.get(self.stream_id)
        if not topic:
            print(f"[WorkerStream] No topic found for stream {self.stream_id}", flush=True)
            return

        try:
            self.publisher = self.context.zenoh_session.declare_publisher(topic)
            self.context.publishers[self.stream_id] = self.publisher
            print(f"[WorkerStream] Publisher created: {self.stream_id} -> {topic}", flush=True)
        except Exception as e:
            print(f"[WorkerStream] Failed to create publisher: {e}", flush=True)

    def write(self, data: bytes) -> bool:
        """Publish data immediately through Zenoh."""
        if self.publisher is None:
            print(f"[WorkerStream] Publisher not initialized for {self.stream_id}", flush=True)
            return False

        try:
            self.publisher.put(data)
            print(f"[WorkerStream] Published {len(data)} bytes to {self.stream_id}", flush=True)
            return True
        except Exception as e:
            print(f"[WorkerStream] Failed to publish: {e}", flush=True)
            return False

    def close(self):
        """Close the underlying Zenoh endpoint."""
        if self.publisher is not None:
            try:
                # The Zenoh Python binding will clean itself up.
                self.publisher = None
            except Exception as e:
                print(f"[WorkerStream] Error closing publisher: {e}", flush=True)


class WorkerInputStream:
    """Input stream backed by a Zenoh subscription."""

    def __init__(self, stream_id: str, context: WorkerStreamContext):
        self.stream_id = stream_id
        self.context = context
        self.subscriber = None
        self._init_subscriber()

    def _init_subscriber(self):
        """Create the Zenoh subscriber."""
        # Make sure Zenoh session is initialized.
        if self.context.zenoh_session is None:
            if not init_zenoh_session():
                print(f"[WorkerStream] Failed to init Zenoh for input stream {self.stream_id}", flush=True)
                return

        # Get topic
        topic = self.context.stream_topics.get(self.stream_id)
        if not topic:
            print(f"[WorkerStream] No topic found for stream {self.stream_id}", flush=True)
            return

        # Initialize the buffer zone
        if self.stream_id not in self.context.input_buffers:
            self.context.input_buffers[self.stream_id] = []

        try:
            # Create Subscriber, switch function cumulative data to the buffer zone
            def on_data(sample):
                data = bytes(sample.payload)
                self.context.input_buffers[self.stream_id].append(data)
                print(f"[WorkerStream] Received {len(data)} bytes on {self.stream_id}", flush=True)

            self.subscriber = self.context.zenoh_session.declare_subscriber(topic, on_data)
            self.context.subscribers[self.stream_id] = self.subscriber
            print(f"[WorkerStream] Subscriber created: {self.stream_id} -> {topic}", flush=True)
        except Exception as e:
            print(f"[WorkerStream] Failed to create subscriber: {e}", flush=True)

    def read(self, timeout_ms: int = 1000) -> Optional[bytes]:
        """Read the next buffered message."""
        import time
        start = time.time()

        while True:
            # Check the buffer zone.
            if self.stream_id in self.context.input_buffers:
                buffer = self.context.input_buffers[self.stream_id]
                if len(buffer) > 0:
                    return buffer.pop(0)  # FIFO

            # Timeout Check
            elapsed_ms = (time.time() - start) * 1000
            if elapsed_ms >= timeout_ms:
                return None

            # Short hibernation to avoid CPU emptiness.
            time.sleep(0.001)

    def close(self):
        """Close the underlying Zenoh endpoint."""
        if self.subscriber is not None:
            try:
                # The Zenoh Python binding will clean itself up.
                self.subscriber = None
            except Exception as e:
                print(f"[WorkerStream] Error closing subscriber: {e}", flush=True)


def cleanup_worker_streams():
    """Release Worker stream resources."""
    global _worker_context
    if _worker_context is None:
        return

    # Close all Publisters
    for pub in _worker_context.publishers.values():
        try:
            # Zenoh will clean itself up.
            pass
        except Exception as e:
            print(f"[WorkerStream] Error closing publisher: {e}", flush=True)

    # Close All Subscribers
    for sub in _worker_context.subscribers.values():
        try:
            # Zenoh will clean itself up.
            pass
        except Exception as e:
            print(f"[WorkerStream] Error closing subscriber: {e}", flush=True)

    # Close Zenoh session
    if _worker_context.zenoh_session is not None:
        try:
            _worker_context.zenoh_session.close()
            print(f"[WorkerStream] Zenoh session closed (PID={os.getpid()})", flush=True)
        except Exception as e:
            print(f"[WorkerStream] Error closing Zenoh session: {e}", flush=True)

    _worker_context.publishers.clear()
    _worker_context.subscribers.clear()
    _worker_context.input_buffers.clear()
    _worker_context.zenoh_session = None


# Exported API
__all__ = [
    'WorkerStreamContext',
    'WorkerOutputStream',
    'WorkerInputStream',
    'get_worker_context',
    'set_worker_context',
    'init_zenoh_session',
    'cleanup_worker_streams',
    'is_worker_mode',
]
