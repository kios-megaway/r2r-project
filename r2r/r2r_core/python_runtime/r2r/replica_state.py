"""State transfer context for replica-safe, request-driven compute services."""
from dataclasses import dataclass


@dataclass(frozen=True)
class StateContext:
    """Version and partition identity supplied by the owning coordinator.

    Partitioned hooks export/import ONLY affinity_key. Mergeable hooks expose
    commutative, associative, idempotent updates; their results are eventually
    consistent. Hooks execute between requests on the Worker's owner thread.
    """
    affinity_key: str
    version: int
    epoch: int
    state_format: str
    request_id: str = ''
    replica_id: str = ''
    update_id: str = ''
