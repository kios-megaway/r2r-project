"""
Simulation Environment Data Structures & Schema for R2R Heterogeneous Scheduler.

Aligns with scheduler-design-handoff.md:
- Section 2.2: Core mathematical symbols (N, F_v, M_nb, Y_n, S^(0), R, T_mn, P_f, D_f, eps_f, w_j, mode_j)
- Section 3.4: R2R primitive contract scheduling schema
- Section 4.1: High-fidelity DES principles (exogenous events vs endogenous state)
- Section 4.2: Heterogeneous node topologies, network links, and 4 workload classes
"""

from dataclasses import dataclass, field
from enum import Enum
from typing import Dict, List, Optional, Set, Tuple, Any
import numpy as np


class RoutingMode(str, Enum):
    AFFINITY = "affinity"  # Stream affinity binding (e.g. VLA control / interactive dialogue)
    POOL = "pool"          # Stateless shared request pool (e.g. visual detection / VLM verification)


class PriorityClass(str, Enum):
    CRITICAL = "critical"  # w_j = 10.0
    HIGH = "high"          # w_j = 5.0
    NORMAL = "normal"      # w_j = 2.0
    LOW = "low"            # w_j = 1.0


PRIORITY_WEIGHTS: Dict[PriorityClass, float] = {
    PriorityClass.CRITICAL: 10.0,
    PriorityClass.HIGH: 5.0,
    PriorityClass.NORMAL: 2.0,
    PriorityClass.LOW: 1.0,
}


class InstanceState(str, Enum):
    LOADING = "LOADING"    # Warmed up / loading model weights, holding VRAM reservation
    READY = "READY"        # Ready for serving requests
    DRAINING = "DRAINING"  # In-flight draining before decommissioning / migrating
    PAUSED = "PAUSED"      # Preempted / paused, state retained or swapped out


class HandoffFallback(str, Enum):
    NONE = "none"                  # Strict Make-Before-Break only
    PAUSE_RESUME = "pause_resume"  # Fallback to Pause-and-Resume when VRAM tight / preempted


@dataclass
class ServiceContract:
    """R2R Primitive Service Contract & Scheduling Metadata."""
    service_id: str
    name: str
    routing_mode: RoutingMode
    priority_class: PriorityClass
    preemptible: bool = True
    stateful_handoff: bool = False
    handoff_fallback: HandoffFallback = HandoffFallback.PAUSE_RESUME
    min_replicas: int = 1
    max_replicas: int = 3
    deadline_ms: float = 100.0          # Relative deadline D_f (ms)
    target_miss_rate: float = 0.02      # Target maximum violation rate epsilon_f
    period_ms: Optional[float] = None   # Release period P_f (ms) for periodic workflows

    # Resource and execution baseline profile
    vram_req_mb: float = 2048.0         # VRAM footprint m_{j,b} (MB)
    ram_req_mb: float = 1024.0          # Host RAM footprint (MB)
    warmup_time_mean_s: float = 2.0     # Mean warmup/load time R_{j,n} (s)
    warmup_time_std_s: float = 0.2
    base_exec_time_ms: float = 25.0     # Base cold-benchmark latency S^{(0)} (ms)
    eligible_nodes: List[str] = field(default_factory=list)  # Feasible node set F_v

    @property
    def weight(self) -> float:
        return PRIORITY_WEIGHTS[self.priority_class]


@dataclass
class NodeCapacity:
    """Hardware capacity and limits for a cluster node."""
    node_id: str
    node_type: str                      # 'manipulator', 'patrol', 'compute'
    vram_total_mb: float                # M_{n, VRAM} (MB)
    ram_total_mb: float                 # M_{n, RAM} (MB)
    gpu_sm_count: int                   # Number of SMs / compute capability indicator
    base_noise_vram_mb: float = 512.0   # OS / system baseline VRAM overhead m_{n, VRAM}^0
    base_noise_ram_mb: float = 1024.0   # OS baseline RAM overhead
    thermal_threshold_c: float = 75.0   # Thermal throttle threshold T_{th} (Celsius)
    hardware_tags: Set[str] = field(default_factory=set)  # e.g., {'camera', 'arm', 'cuda', 'edge'}


@dataclass
class ServiceInstance:
    """A deployed instance of a service on a node."""
    instance_id: str
    service_id: str
    node_id: str
    state: InstanceState
    allocated_vram_mb: float
    allocated_ram_mb: float
    created_at_s: float
    ready_at_s: Optional[float] = None
    idle_since_s: Optional[float] = None
    last_active_s: float = 0.0
    active_stream_bindings: Set[str] = field(default_factory=set)  # Stream IDs for affinity mode
    queue_depth: int = 0                # In-flight queued requests
    estimated_queue_workload_ms: float = 0.0  # W_k^{queue}(t) in ms
    next_available_time_s: float = 0.0  # A_v: earliest timestamp GPU execution queue is available


@dataclass
class DirectedLinkTelemetry:
    """Dynamic network link telemetry for directed pair (src -> dst)."""
    src_node: str
    dst_node: str
    bandwidth_mbps: float               # B_{m,n}(t)
    base_rtt_ms: float                  # tau_{m,n}(t) (ms)
    jitter_ms: float                    # sigma_{B,m,n} or latency jitter
    packet_loss_rate: float             # [0.0, 1.0]
    last_update_s: float = 0.0
    is_down: bool = False


@dataclass
class NodeRuntimeTelemetry:
    """Dynamic node telemetry at timestamp t."""
    node_id: str
    timestamp_s: float
    gpu_util: float                     # [0.0, 1.0]
    cpu_util: float                     # [0.0, 1.0]
    vram_used_mb: float
    vram_total_mb: float
    vram_bandwidth_proxy: float         # Memory bandwidth contention proxy [0.0, 1.0]
    temperature_c: float
    active_instance_count: int          # |Y_n(t)|

    def feature_vector(self, thermal_th: float = 75.0) -> np.ndarray:
        """
        Congestion feature vector u_n(t):
        [gpu_util, vram_bw_proxy, cpu_util, |Y_n(t)| - 1, max(0, temp - T_th)]^T
        """
        return np.array([
            self.gpu_util,
            self.vram_bandwidth_proxy,
            self.cpu_util,
            max(0.0, float(self.active_instance_count - 1)),
            max(0.0, self.temperature_c - thermal_th)
        ], dtype=np.float64)


@dataclass
class TaskRequest:
    """An individual request in an endogenous / exogenous workload trace."""
    request_id: str
    service_id: str
    source_node: str                    # Originating node m
    stream_id: Optional[str]            # Stream session s for affinity flows
    release_time_s: float               # Arrival timestamp r
    deadline_s: float                   # r + D_f / 1000.0
    payload_size_bytes: int             # Payload bytes d
    priority_weight: float = 1.0

    # Completion records (endogenous)
    routed_instance_id: Optional[str] = None
    routed_node_id: Optional[str] = None
    start_time_s: Optional[float] = None
    completion_time_s: Optional[float] = None
    actual_exec_duration_ms: Optional[float] = None
    is_dropped: bool = False
    drop_reason: Optional[str] = None

    @property
    def latency_ms(self) -> Optional[float]:
        if self.completion_time_s is not None:
            return (self.completion_time_s - self.release_time_s) * 1000.0
        return None

    @property
    def is_met(self) -> bool:
        if self.completion_time_s is not None and not self.is_dropped:
            return self.completion_time_s <= self.deadline_s + 1e-6
        return False
