"""
Discrete-Event Simulation (DES) Core Engine and Event Types.

Implements discrete-event priority queue simulation conforming to Section 4.1:
- Discrete events: REQUEST_ARRIVE, INSTANCE_READY, REQUEST_COMPLETE,
  TELEMETRY_SAMPLE, DWELL_TIMEOUT, COOLDOWN_TIMEOUT, CHANNEL_GLITCH, NODE_JOIN, etc.
- State management: in-flight requests, instance lifecycles, capacity locks.
"""

from dataclasses import dataclass, field
from enum import Enum, auto
import heapq
from typing import Any, Callable, Dict, List, Optional, Tuple
from .models import (
    NodeCapacity, ServiceContract, ServiceInstance, InstanceState,
    TaskRequest, NodeRuntimeTelemetry, DirectedLinkTelemetry
)
from .environment import TruePhysicsEnvironment


class EventType(Enum):
    REQUEST_ARRIVE = auto()
    INSTANCE_READY = auto()
    REQUEST_COMPLETE = auto()
    DRAIN_COMPLETE = auto()
    TELEMETRY_SAMPLE = auto()
    SLOW_TIMESCALE_TICK = auto()
    NODE_JOIN = auto()
    NODE_LEAVE = auto()
    CUSTOM_ACTION = auto()


@dataclass(order=True)
class SimEvent:
    timestamp_s: float
    event_type: EventType = field(compare=False)
    payload: Any = field(compare=False, default=None)
    priority: int = field(compare=True, default=10)  # Lower number = higher priority if timestamps match


class ClusterState:
    """Live state of the simulated cluster."""

    def __init__(self, node_capacities: Dict[str, NodeCapacity],
                 service_contracts: Dict[str, ServiceContract]):
        self.node_capacities: Dict[str, NodeCapacity] = dict(node_capacities)
        self.service_contracts: Dict[str, ServiceContract] = dict(service_contracts)

        # Live instances: instance_id -> ServiceInstance
        self.instances: Dict[str, ServiceInstance] = {}
        # Node instances mapping: node_id -> List[instance_id]
        self.node_instances: Dict[str, List[str]] = {nid: [] for nid in self.node_capacities}

        # Stream binding: stream_id -> instance_id
        self.stream_bindings: Dict[str, str] = {}

        # Capacity and resource locks
        # VRAM used: node_id -> float (MB)
        self.node_vram_used_mb: Dict[str, float] = {
            nid: cap.base_noise_vram_mb for nid, cap in self.node_capacities.items()
        }
        # Peak VRAM recorded: node_id -> float (MB)
        self.node_peak_vram_mb: Dict[str, float] = {
            nid: cap.base_noise_vram_mb for nid, cap in self.node_capacities.items()
        }

        # Last migration / scaling action timestamps (for dwell time checking)
        # key: (service_id, node_id) -> float
        self.last_action_timestamp: Dict[Tuple[str, str], float] = {}

        # Starvation tracking: service_id -> accumulated paused time (s)
        self.service_starvation_s: Dict[str, float] = {
            sid: 0.0 for sid in self.service_contracts
        }
        self.service_paused_since_s: Dict[str, Optional[float]] = {
            sid: None for sid in self.service_contracts
        }

        # Track per-service dominant request source node and payload size
        self.service_source_node: Dict[str, str] = {}
        self.service_payload_bytes: Dict[str, int] = {}
        self.service_stream_sources: Dict[str, str] = {}
        self.service_active_demand_until: Dict[str, float] = {}

        # Safety invariant violation counters
        self.oom_violation_count: int = 0

        # Action history logs
        self.migrations_log: List[Dict[str, Any]] = []
        self.preemptions_log: List[Dict[str, Any]] = []
        self.scaling_log: List[Dict[str, Any]] = []

    def record_request_origin(self, service_id: str, source_node: str, payload_bytes: int,
                              current_time_s: float, stream_id: Optional[str] = None):
        self.service_source_node[service_id] = source_node
        self.service_payload_bytes[service_id] = payload_bytes
        self.service_active_demand_until[service_id] = current_time_s + 5.0
        if stream_id:
            self.service_stream_sources[stream_id] = source_node

    def get_free_vram_mb(self, node_id: str) -> float:
        total = self.node_capacities[node_id].vram_total_mb
        used = self.node_vram_used_mb[node_id]
        return max(0.0, total - used)

    def allocate_instance(self, instance_id: str, service_id: str, node_id: str,
                          current_time_s: float, initial_state: InstanceState = InstanceState.LOADING) -> ServiceInstance:
        """Reserve VRAM and create instance in cluster state."""
        contract = self.service_contracts[service_id]
        cap = self.node_capacities[node_id]

        vram_needed = contract.vram_req_mb
        # Invariant Eq. 4 check
        if self.node_vram_used_mb[node_id] + vram_needed > cap.vram_total_mb + 1e-3:
            self.oom_violation_count += 1

        self.node_vram_used_mb[node_id] += vram_needed
        if self.node_vram_used_mb[node_id] > self.node_peak_vram_mb[node_id]:
            self.node_peak_vram_mb[node_id] = self.node_vram_used_mb[node_id]

        inst = ServiceInstance(
            instance_id=instance_id,
            service_id=service_id,
            node_id=node_id,
            state=initial_state,
            allocated_vram_mb=vram_needed,
            allocated_ram_mb=contract.ram_req_mb,
            created_at_s=current_time_s
        )
        if initial_state == InstanceState.READY:
            inst.ready_at_s = current_time_s
            inst.idle_since_s = current_time_s

        self.instances[instance_id] = inst
        self.node_instances[node_id].append(instance_id)
        return inst

    def release_instance(self, instance_id: str):
        """Free VRAM and remove instance."""
        inst = self.instances.get(instance_id)
        if not inst:
            return

        node_id = inst.node_id
        self.node_vram_used_mb[node_id] = max(
            self.node_capacities[node_id].base_noise_vram_mb,
            self.node_vram_used_mb[node_id] - inst.allocated_vram_mb
        )

        if instance_id in self.node_instances.get(node_id, []):
            self.node_instances[node_id].remove(instance_id)

        # Clean stream bindings
        bound_streams = [s for s, iid in self.stream_bindings.items() if iid == instance_id]
        for s in bound_streams:
            del self.stream_bindings[s]

        del self.instances[instance_id]

    def can_act_on(self, service_id: str, node_id: str, current_time_s: float, dwell_time_s: float = 10.0) -> bool:
        """Check dwell time threshold to prevent thrashing."""
        last_t = self.last_action_timestamp.get((service_id, node_id), -999.0)
        return (current_time_s - last_t) >= dwell_time_s

    def record_action(self, service_id: str, node_id: str, current_time_s: float):
        self.last_action_timestamp[(service_id, node_id)] = current_time_s

    def get_ready_instances(self, service_id: Optional[str] = None) -> List[ServiceInstance]:
        """List ready instances, optionally filtered by service_id."""
        res = [inst for inst in self.instances.values() if inst.state == InstanceState.READY]
        if service_id:
            res = [inst for inst in res if inst.service_id == service_id]
        return res
