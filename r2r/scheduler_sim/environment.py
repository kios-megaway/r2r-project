"""
Underlying True Physics Environment for High-Fidelity Simulation.

Implements Section 4.1 principles:
1. Exogenous traces (arrivals, payloads, wireless channel degradation, node join/leave)
   separate from endogenous states (queueing, GPU slowdown, warmup, overlap).
2. Ground-truth non-linear interference and thermal throttling model:
   - When GPU utilization > 80%, super-linear slowdown occurs.
   - VRAM bandwidth contention proxy causes memory-bound model degradation.
   - Thermal throttling penalty when temperature > threshold.
   - Stochastic noise (unobserved by baseline static profiles).
3. Directed wireless channel simulation with distance/corridor fading, jitter, and packet transmission time.
"""

import math
from typing import Dict, List, Optional, Tuple, Any
import numpy as np
from .models import DirectedLinkTelemetry, NodeRuntimeTelemetry, NodeCapacity


class TruePhysicsEnvironment:
    """
    Simulates the unobservable (or imperfectly observable) physical reality:
    - True GPU execution latency under non-linear multi-task contention
    - Dynamic thermal accumulation and dissipation
    - Time-varying directed wireless/wired network channels
    """

    def __init__(self, node_capacities: Dict[str, NodeCapacity], seed: int = 42):
        self.node_capacities = node_capacities
        self.rng = np.random.RandomState(seed)

        # Link states: (src, dst) -> DirectedLinkTelemetry
        self.links: Dict[Tuple[str, str], DirectedLinkTelemetry] = {}
        self._init_links()

        # Node thermal states: node_id -> temperature_c
        self.node_temperatures: Dict[str, float] = {
            nid: 45.0 for nid in node_capacities.keys()
        }

        # Corridor fading / wireless disturbance trajectories
        # e.g., (node_id, start_s, end_s, bandwidth_factor, rtt_factor)
        self.channel_disturbances: List[Dict[str, Any]] = []

    def _init_links(self):
        """Initialize all pairs of directed communication links."""
        node_ids = list(self.node_capacities.keys())
        for src in node_ids:
            for dst in node_ids:
                if src == dst:
                    # Local loopback / shared memory: high bandwidth, near-zero RTT
                    self.links[(src, dst)] = DirectedLinkTelemetry(
                        src_node=src,
                        dst_node=dst,
                        bandwidth_mbps=80000.0,  # ~10 GB/s shm
                        base_rtt_ms=0.06,        # ~60 us shm latency as measured in manuscript Section 4.2
                        jitter_ms=0.02,
                        packet_loss_rate=0.0
                    )
                else:
                    src_cap = self.node_capacities[src]
                    dst_cap = self.node_capacities[dst]

                    # Wired vs Wireless
                    is_both_wired = ("wired" in src_cap.hardware_tags and "wired" in dst_cap.hardware_tags)
                    if is_both_wired:
                        # 10 GbE / 1 GbE wired LAN
                        bw = 1000.0   # 1 Gbps typical LAN
                        rtt = 0.8     # 0.8 ms
                        jitter = 0.2
                        loss = 0.0001
                    else:
                        # Wi-Fi 6 / 5 GHz wireless LAN
                        bw = 300.0    # 300 Mbps
                        rtt = 3.5     # 3.5 ms
                        jitter = 1.2
                        loss = 0.005

                    self.links[(src, dst)] = DirectedLinkTelemetry(
                        src_node=src,
                        dst_node=dst,
                        bandwidth_mbps=bw,
                        base_rtt_ms=rtt,
                        jitter_ms=jitter,
                        packet_loss_rate=loss
                    )

    def register_dynamic_node(self, node: NodeCapacity):
        """Register a newly joined dynamic node at runtime."""
        self.node_capacities[node.node_id] = node
        self.node_temperatures[node.node_id] = 45.0
        # Initialize links to and from all existing nodes
        for other_id in list(self.node_capacities.keys()):
            # local
            if other_id == node.node_id:
                self.links[(node.node_id, node.node_id)] = DirectedLinkTelemetry(
                    src_node=node.node_id, dst_node=node.node_id,
                    bandwidth_mbps=80000.0, base_rtt_ms=0.06, jitter_ms=0.02, packet_loss_rate=0.0
                )
            else:
                self.links[(node.node_id, other_id)] = DirectedLinkTelemetry(
                    src_node=node.node_id, dst_node=other_id,
                    bandwidth_mbps=1000.0, base_rtt_ms=0.8, jitter_ms=0.2, packet_loss_rate=0.0001
                )
                self.links[(other_id, node.node_id)] = DirectedLinkTelemetry(
                    src_node=other_id, dst_node=node.node_id,
                    bandwidth_mbps=1000.0, base_rtt_ms=0.8, jitter_ms=0.2, packet_loss_rate=0.0001
                )

    def add_channel_disturbance(self, node_id: str, start_s: float, end_s: float,
                                bandwidth_factor: float, rtt_multiplier: float,
                                spike_noise: bool = True):
        """Register a dynamic channel disturbance (e.g. Corridor fading in S3)."""
        self.channel_disturbances.append({
            "node_id": node_id,
            "start_s": start_s,
            "end_s": end_s,
            "bandwidth_factor": bandwidth_factor,
            "rtt_multiplier": rtt_multiplier,
            "spike_noise": spike_noise
        })

    def get_effective_link(self, src: str, dst: str, current_time_s: float) -> DirectedLinkTelemetry:
        """Get the true dynamic link conditions at current_time_s."""
        base_link = self.links[(src, dst)]
        if src == dst:
            return base_link

        bw = base_link.bandwidth_mbps
        rtt = base_link.base_rtt_ms
        jitter = base_link.jitter_ms
        loss = base_link.packet_loss_rate

        # Check active disturbances
        for dist in self.channel_disturbances:
            if (dist["node_id"] == src or dist["node_id"] == dst) and (dist["start_s"] <= current_time_s <= dist["end_s"]):
                bw *= dist["bandwidth_factor"]
                rtt *= dist["rtt_multiplier"]
                jitter *= 2.0
                loss = max(loss, 0.03)

                # Check for short 2s glitch spike noise (as in S3)
                if dist.get("spike_noise", False):
                    # Periodic 2s glitch every 10s within the window
                    in_window_t = current_time_s - dist["start_s"]
                    if (in_window_t % 10.0) < 2.0:
                        bw *= 0.5
                        rtt += 15.0  # +15ms spike

        # Small Gaussian stochastic drift
        bw_noisy = max(1.0, bw * (1.0 + self.rng.normal(0, 0.05)))
        rtt_noisy = max(0.1, rtt + self.rng.normal(0, jitter))

        return DirectedLinkTelemetry(
            src_node=src,
            dst_node=dst,
            bandwidth_mbps=bw_noisy,
            base_rtt_ms=rtt_noisy,
            jitter_ms=jitter,
            packet_loss_rate=loss,
            last_update_s=current_time_s,
            is_down=base_link.is_down
        )

    def calculate_transmission_time_ms(self, src: str, dst: str, payload_bytes: int, current_time_s: float) -> float:
        """Calculate true end-to-end payload transmission time (ms)."""
        if src == dst:
            return 0.06 + (payload_bytes / (1024 * 1024)) * 0.01  # shm transfer

        link = self.get_effective_link(src, dst, current_time_s)
        if link.is_down:
            return 999999.0

        # Bandwidth in bytes/ms = (bw_mbps * 1e6 / 8) / 1000
        bytes_per_ms = (link.bandwidth_mbps * 1e6 / 8.0) / 1000.0
        xfer_ms = payload_bytes / max(1.0, bytes_per_ms)

        return link.base_rtt_ms + xfer_ms

    def update_node_thermals(self, current_time_s: float, dt_s: float,
                             node_gpu_utils: Dict[str, float]):
        """Physics model of thermal accumulation and dissipation."""
        # 2. Update thermal state with realistic steady-state temperature (~30-95 C)
        for nid, cap in self.node_capacities.items():
            gpu_u = node_gpu_utils.get(nid, 0.0)
            curr_temp = self.node_temperatures[nid]

            # Ambient temp ~25 C, target steady-state temp up to ~88 C at full GPU load
            # tau_thermal ~= 20 s -> heat_out = 0.05 * (T - 25), heat_in = 3.2 * (gpu_u ** 1.5)
            heat_in = 3.2 * (gpu_u ** 1.5)
            heat_out = 0.05 * (curr_temp - 25.0)

            new_temp = curr_temp + (heat_in - heat_out) * dt_s
            self.node_temperatures[nid] = float(np.clip(new_temp, 25.0, 95.0))

    def compute_true_execution_time_ms(self, service_id: str, node_id: str,
                                       base_exec_ms: float,
                                       gpu_util: float,
                                       vram_bw_proxy: float,
                                       cpu_util: float,
                                       active_instances: int) -> float:
        """
        Ground-truth non-linear interference function.
        Simulates:
        - Baseline hardware disparity (SM count scaling)
        - Memory bandwidth saturation
        - Superlinear GPU queueing / context switching when utilization > 80%
        - Thermal throttling penalty when temp > threshold
        - Real unobserved interaction terms (e.g. cross-term of GPU util * VRAM bw)
        """
        cap = self.node_capacities[node_id]

        # 1. Hardware baseline scale relative to standard 48 SMs
        hw_speedup = (cap.gpu_sm_count / 48.0) ** 0.8
        nominal_ms = base_exec_ms / max(0.2, hw_speedup)

        # 2. Linear feature effects
        temp = self.node_temperatures[node_id]
        thermal_excess = max(0.0, temp - cap.thermal_threshold_c)

        # 3. Super-linear contention effects (the "unmodeled reality")
        # When gpu_util > 0.8, queueing delay explodes
        superlinear_gpu = max(0.0, gpu_util - 0.75) ** 2.2 * 3.5

        # Multi-model concurrent cache trashing / SM contention
        concurrency_penalty = max(0.0, float(active_instances - 1)) * 0.12

        # VRAM memory bandwidth bottleneck
        mem_penalty = (vram_bw_proxy ** 2.0) * 0.35

        # Thermal throttling (severe clock reduction when overheating)
        thermal_penalty = thermal_excess * 0.06

        # Cross term: high memory contention under high GPU util
        cross_term = gpu_util * vram_bw_proxy * 0.25

        total_inflation = 1.0 + superlinear_gpu + concurrency_penalty + mem_penalty + thermal_penalty + cross_term

        # Heteroscedastic noise (noise increases under high load)
        noise_std = 0.03 + 0.08 * gpu_util
        noise = self.rng.normal(0, noise_std)

        realized_ms = nominal_ms * total_inflation * (1.0 + noise)
        return max(nominal_ms * 0.5, realized_ms)
