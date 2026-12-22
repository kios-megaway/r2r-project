"""
Slow Timescale Lyapunov Controller (Event-Driven & Periodic Control).

Directly implements Section 3.3 of scheduler-design-handoff.md:
1. Virtual Queues tracking:
   - Z_f(t): Periodic violation queue: Z_f(t_{k+1}) = max(0, Z_f(t_k) + 1{L_f > D_f} - \epsilon_f)
   - Q_j(t): Request waiting backlog queue
   - H_j(t): Anti-starvation queue: H_j(t_{k+1}) = H_j(t_k) + \Delta_k / \tau_0 if paused, else decay
2. Candidate Action Space & Hard Constraint Masks:
   - KEEP: default no-op
   - MIGRATE(j/s, A -> B): Make-Before-Break or Pause-and-Resume
   - SCALE_OUT(j, n): Expand pool replica on node n
   - SCALE_IN(j, n): Reclaim idle replica after cooldown
   - PREEMPT_AND_PLACE(j_hi, n, V_vic): Preempt lower-priority victims to place high-priority service
3. Lyapunov Drift-Plus-Penalty Minimization:
   a* = argmin_{a \in A_valid} [ Drift(a) + V * Cost(a) ]
   Cost(a) accounts for warmup time, VRAM overlap, preemption interruption, and resident VRAM.
"""

from dataclasses import dataclass, field
from enum import Enum, auto
import time
from typing import Any, Dict, List, Optional, Set, Tuple
import numpy as np

from .models import (
    NodeCapacity, ServiceContract, ServiceInstance, InstanceState,
    PriorityClass, RoutingMode, HandoffFallback, PRIORITY_WEIGHTS,
    NodeRuntimeTelemetry
)
from .engine import ClusterState
from .profiler import OnlineInterferenceProfiler


class ActionType(str, Enum):
    KEEP = "KEEP"
    MIGRATE = "MIGRATE"
    SCALE_OUT = "SCALE_OUT"
    SCALE_IN = "SCALE_IN"
    PREEMPT_AND_PLACE = "PREEMPT_AND_PLACE"
    DEFER = "DEFER"


@dataclass
class SchedulerAction:
    action_type: ActionType
    service_id: Optional[str] = None
    stream_id: Optional[str] = None
    src_node: Optional[str] = None
    dst_node: Optional[str] = None
    target_instance_id: Optional[str] = None
    victim_instance_ids: List[str] = field(default_factory=list)
    score: float = 0.0
    estimated_drift: float = 0.0
    estimated_penalty: float = 0.0


class SlowTimescaleLyapunovController:
    """
    Event-driven Lyapunov drift-plus-penalty optimizer.
    Completes single-step evaluation in 1-5 ms for N <= 15 nodes.
    """

    def __init__(self,
                 V_parameter: float = 10.0,
                 c_mig: float = 1.0,
                 c_ovl: float = 0.5,
                 c_pre: float = 5.0,
                 c_res: float = 0.01,
                 cooldown_s: float = 20.0,
                 dwell_s: float = 10.0,
                 lookahead_window_s: float = 5.0):
        self.V = V_parameter
        self.c_mig = c_mig
        self.c_ovl = c_ovl
        self.c_pre = c_pre
        self.c_res = c_res
        self.cooldown_s = cooldown_s
        self.dwell_s = dwell_s
        self.lookahead_window_s = lookahead_window_s

        # Virtual Queues
        # Z_f: service_id -> float
        self.Z_f: Dict[str, float] = {}
        # Q_j: service_id -> float
        self.Q_j: Dict[str, float] = {}
        # H_j: service_id -> float
        self.H_j: Dict[str, float] = {}

        self.last_decision_time_s: float = 0.0

    def init_queues(self, service_contracts: Dict[str, ServiceContract]):
        for sid, contract in service_contracts.items():
            self.Z_f[sid] = 0.0
            self.Q_j[sid] = 0.0
            self.H_j[sid] = 0.0

    def update_virtual_queues(self,
                              cluster_state: ClusterState,
                              current_time_s: float,
                              completed_requests_since_last: List[Any]):
        """Update Z_f, Q_j, H_j at decision epoch t_k."""
        dt = max(0.01, current_time_s - self.last_decision_time_s) if self.last_decision_time_s > 0 else 0.1
        self.last_decision_time_s = current_time_s

        # 1. Update Z_f (Periodic violation queue)
        # Z_f(t_{k+1}) = max(0, Z_f(t_k) + sum(1{L_f > D_f} - eps_f))
        for sid, contract in cluster_state.service_contracts.items():
            if contract.period_ms is not None:
                # Periodic service
                reqs = [r for r in completed_requests_since_last if r.service_id == sid]
                if reqs:
                    violations = sum(1.0 for r in reqs if not r.is_met)
                    allowed = contract.target_miss_rate * len(reqs)
                    self.Z_f[sid] = min(200.0, max(0.0, self.Z_f[sid] + (violations - allowed)))
                else:
                    # Natural slight decay when no violations
                    self.Z_f[sid] = max(0.0, self.Z_f[sid] - contract.target_miss_rate * (dt / (contract.period_ms / 1000.0)))

        # 2. Update Q_j (Backlog queue + unserved demand)
        for sid, contract in cluster_state.service_contracts.items():
            in_flight = sum(inst.queue_depth for inst in cluster_state.instances.values() if inst.service_id == sid)
            ready_cnt = sum(1 for inst in cluster_state.instances.values()
                            if inst.service_id == sid and inst.state == InstanceState.READY)
            has_recent_demand = cluster_state.service_active_demand_until.get(sid, -1.0) >= current_time_s
            unserved_penalty = 8.0 if (ready_cnt == 0 and has_recent_demand) else 0.0
            self.Q_j[sid] = float(in_flight) + unserved_penalty

        # 3. Update H_j (Anti-starvation queue) & track starvation duration
        tau_0 = 1.0  # reference time unit = 1 second
        for sid, contract in cluster_state.service_contracts.items():
            active_cnt = sum(1 for inst in cluster_state.instances.values()
                             if inst.service_id == sid and inst.state in (InstanceState.READY, InstanceState.LOADING))
            has_recent_demand = cluster_state.service_active_demand_until.get(sid, -1.0) >= current_time_s
            if active_cnt < contract.min_replicas and has_recent_demand:
                # Service is starved/preempted
                self.H_j[sid] += dt / tau_0
                if cluster_state.service_paused_since_s.get(sid) is None:
                    cluster_state.service_paused_since_s[sid] = current_time_s
                paused_dur = current_time_s - cluster_state.service_paused_since_s[sid]
                if paused_dur > cluster_state.service_starvation_s.get(sid, 0.0):
                    cluster_state.service_starvation_s[sid] = paused_dur
            else:
                gamma_h = 0.5
                self.H_j[sid] = max(0.0, self.H_j[sid] - gamma_h * dt / tau_0)
                cluster_state.service_paused_since_s[sid] = None

    def select_action(self,
                      event_trigger: str,
                      cluster_state: ClusterState,
                      profiler: OnlineInterferenceProfiler,
                      node_telemetries: Dict[str, NodeRuntimeTelemetry],
                      current_time_s: float) -> SchedulerAction:
        """
        Evaluate candidate actions via Drift-Plus-Penalty.
        Completes in 1-5 ms by pruning invalid actions via hard constraint masks.
        """
        start_t = time.perf_counter()

        # Default action: KEEP
        best_action = SchedulerAction(action_type=ActionType.KEEP, score=0.0)
        best_score = 0.0  # KEEP relative score is 0.0

        contracts = cluster_state.service_contracts
        nodes = cluster_state.node_capacities

        # Identify candidate services to evaluate
        cand_services: Set[str] = set()
        if any(k in event_trigger for k in ("OVERLOAD", "DEGRADED", "NO_READY_INSTANCE")):
            parts = event_trigger.split(":")
            if len(parts) > 1:
                target_id = parts[1]
                if target_id in contracts:
                    cand_services.add(target_id)
                elif target_id in cluster_state.stream_bindings:
                    inst_id = cluster_state.stream_bindings[target_id]
                    inst = cluster_state.instances.get(inst_id)
                    if inst:
                        cand_services.add(inst.service_id)
        if not cand_services:
            cand_services = set(contracts.keys())

        for sid in cand_services:
            contract = contracts[sid]
            weight = contract.weight

            # Active instances (READY or LOADING; ignore DRAINING for replica count)
            current_instances = [
                inst for inst in cluster_state.instances.values()
                if inst.service_id == sid and inst.state in (InstanceState.READY, InstanceState.LOADING)
            ]
            has_loading = any(inst.state == InstanceState.LOADING for inst in current_instances)
            has_recent_demand = (
                cluster_state.service_active_demand_until.get(sid, -1.0) >= current_time_s
                or event_trigger.endswith(f":{sid}")
            )

            # --- Option 1: SCALE_IN check for idle redundant replicas ---
            if len(current_instances) > contract.min_replicas:
                for inst in current_instances:
                    # Check if idle > cooldown and no active affinity streams bound
                    if inst.state == InstanceState.READY and inst.queue_depth == 0 and not inst.active_stream_bindings:
                        idle_time = current_time_s - (inst.idle_since_s or current_time_s)
                        if idle_time >= self.cooldown_s:
                            act = SchedulerAction(
                                action_type=ActionType.SCALE_IN,
                                service_id=sid,
                                target_instance_id=inst.instance_id,
                                src_node=inst.node_id
                            )
                            score, drift, penalty = self._eval_drift_plus_penalty(act, cluster_state, profiler, node_telemetries, current_time_s)
                            if score < best_score:
                                best_score = score
                                act.score = score
                                act.estimated_drift = drift
                                act.estimated_penalty = penalty
                                best_action = act

            # Do not issue concurrent migrations/scale-outs for a service already warming up a replica
            if has_loading or not has_recent_demand:
                continue

            # Count active affinity streams needing replicas
            active_streams = {
                s for s, iid in cluster_state.stream_bindings.items()
                if iid in cluster_state.instances and cluster_state.instances[iid].service_id == sid
            }
            need_more_affinity_replicas = (
                contract.routing_mode == RoutingMode.AFFINITY
                and len(current_instances) < contract.max_replicas
                and (
                    len(current_instances) < contract.min_replicas
                    or len(active_streams) > len(current_instances)
                    or (self.Q_j.get(sid, 0.0) > 2.0 and len(current_instances) < min(contract.max_replicas, max(2, len(active_streams))))
                )
            )
            allow_scale_base = (
                len(current_instances) < contract.max_replicas
                and (
                    contract.routing_mode == RoutingMode.POOL
                    or len(current_instances) < contract.min_replicas
                    or need_more_affinity_replicas
                )
            )

            # --- Option 2: SCALE_OUT or MIGRATE across eligible nodes ---
            for dst_nid in contract.eligible_nodes:
                if dst_nid not in nodes:
                    continue
                # Dwell time anti-thrashing check (relaxed when service has 0 active instances)
                if len(current_instances) > 0 and not cluster_state.can_act_on(sid, dst_nid, current_time_s, self.dwell_s):
                    continue

                vram_req = contract.vram_req_mb
                free_vram = cluster_state.get_free_vram_mb(dst_nid)
                existing_on_dst = any(inst.node_id == dst_nid for inst in current_instances)
                if existing_on_dst:
                    continue

                # Check direct capacity (Case A)
                if free_vram >= vram_req:
                    # Direct SCALE_OUT or initial placement
                    if allow_scale_base:
                        act = SchedulerAction(
                            action_type=ActionType.SCALE_OUT,
                            service_id=sid,
                            dst_node=dst_nid
                        )
                        score, drift, penalty = self._eval_drift_plus_penalty(act, cluster_state, profiler, node_telemetries, current_time_s)
                        if score < best_score:
                            best_score = score
                            act.score = score
                            act.estimated_drift = drift
                            act.estimated_penalty = penalty
                            best_action = act

                    # MIGRATE from a slower/congested node to dst_nid
                    for inst in current_instances:
                        if inst.node_id != dst_nid and inst.state == InstanceState.READY:
                            if not cluster_state.can_act_on(sid, inst.node_id, current_time_s, self.dwell_s):
                                continue
                            stream_id = next(iter(inst.active_stream_bindings), None)
                            act = SchedulerAction(
                                action_type=ActionType.MIGRATE,
                                service_id=sid,
                                stream_id=stream_id,
                                src_node=inst.node_id,
                                dst_node=dst_nid,
                                target_instance_id=inst.instance_id
                            )
                            score, drift, penalty = self._eval_drift_plus_penalty(act, cluster_state, profiler, node_telemetries, current_time_s)
                            if score < best_score:
                                best_score = score
                                act.score = score
                                act.estimated_drift = drift
                                act.estimated_penalty = penalty
                                best_action = act

                # Case B: VRAM deficient -> Check Preemption of lower-priority victims
                # Allow preemption when service needs placement (0 replicas, stream isolation, or high backlog/violations)
                elif allow_scale_base and (len(current_instances) == 0 or need_more_affinity_replicas or self.Z_f.get(sid, 0.0) > 3.0 or self.Q_j.get(sid, 0.0) > 2.0):
                    deficit = vram_req - free_vram
                    victims = self._find_min_cost_victims(dst_nid, contract.priority_class, deficit, cluster_state)
                    if victims is not None:
                        act = SchedulerAction(
                            action_type=ActionType.PREEMPT_AND_PLACE,
                            service_id=sid,
                            dst_node=dst_nid,
                            victim_instance_ids=victims
                        )
                        score, drift, penalty = self._eval_drift_plus_penalty(act, cluster_state, profiler, node_telemetries, current_time_s)
                        if score < best_score:
                            best_score = score
                            act.score = score
                            act.estimated_drift = drift
                            act.estimated_penalty = penalty
                            best_action = act
                # Case C: VRAM deficient for an existing overloaded/slow instance -> Preempt to migrate onto a faster node
                elif len(current_instances) > 0 and (self.Z_f.get(sid, 0.0) > 2.0 or self.Q_j.get(sid, 0.0) > 2.0):
                    deficit = vram_req - free_vram
                    victims = self._find_min_cost_victims(dst_nid, contract.priority_class, deficit, cluster_state)
                    if victims is not None:
                        for inst in current_instances:
                            if inst.node_id != dst_nid and inst.state == InstanceState.READY:
                                if not cluster_state.can_act_on(sid, inst.node_id, current_time_s, self.dwell_s):
                                    continue
                                stream_id = next(iter(inst.active_stream_bindings), None)
                                act = SchedulerAction(
                                    action_type=ActionType.PREEMPT_AND_PLACE,
                                    service_id=sid,
                                    stream_id=stream_id,
                                    src_node=inst.node_id,
                                    dst_node=dst_nid,
                                    target_instance_id=inst.instance_id,
                                    victim_instance_ids=victims
                                )
                                score, drift, penalty = self._eval_drift_plus_penalty(act, cluster_state, profiler, node_telemetries, current_time_s)
                                if score < best_score:
                                    best_score = score
                                    act.score = score
                                    act.estimated_drift = drift
                                    act.estimated_penalty = penalty
                                    best_action = act

        return best_action

    def _find_min_cost_victims(self,
                               node_id: str,
                               requester_prio: PriorityClass,
                               vram_deficit_mb: float,
                               cluster_state: ClusterState) -> Optional[List[str]]:
        """
        Find minimal cost victim instances on node_id to free up at least vram_deficit_mb.
        Only candidates with strictly lower priority and preemptible=True are allowed.
        """
        req_weight = PRIORITY_WEIGHTS[requester_prio]
        candidates: List[ServiceInstance] = []

        for iid in cluster_state.node_instances.get(node_id, []):
            inst = cluster_state.instances.get(iid)
            if not inst or inst.state == InstanceState.DRAINING:
                continue
            contract = cluster_state.service_contracts[inst.service_id]
            if contract.preemptible and contract.weight < req_weight:
                candidates.append(inst)

        # Sort candidates: (1) redundant replicas first, (2) lowest priority, (3) lowest starvation queue H_j
        def victim_cost(inst: ServiceInstance):
            contract = cluster_state.service_contracts[inst.service_id]
            h_val = self.H_j.get(inst.service_id, 0.0)
            is_redundant = sum(1 for o in cluster_state.instances.values() if o.service_id == inst.service_id) > contract.min_replicas
            redundancy_bonus = 0.0 if is_redundant else 100.0
            return redundancy_bonus + contract.weight * (1.0 + 0.1 * h_val)

        candidates.sort(key=victim_cost)

        freed = 0.0
        selected: List[str] = []
        for inst in candidates:
            selected.append(inst.instance_id)
            freed += inst.allocated_vram_mb
            if freed >= vram_deficit_mb:
                return selected

        return None  # Cannot satisfy deficit

    def _predict_node_e2e_ms(self,
                             sid: str,
                             node_id: str,
                             source_node: str,
                             payload_bytes: int,
                             cluster_state: ClusterState,
                             profiler: OnlineInterferenceProfiler,
                             node_telemetries: Dict[str, NodeRuntimeTelemetry],
                             current_time_s: float,
                             add_instance_load: bool = False) -> Tuple[float, float]:
        """
        Predict end-to-end latency (xfer + predicted exec with UCB) on node_id.
        Returns (e2e_ms, sigma_ms).
        """
        telem = node_telemetries.get(node_id)
        cap = cluster_state.node_capacities.get(node_id)
        if telem and cap:
            f_vec = telem.feature_vector(thermal_th=cap.thermal_threshold_c).copy()
            if add_instance_load:
                # Account for expected incremental concurrency & GPU load of placing the service
                contract = cluster_state.service_contracts[sid]
                f_vec[0] = min(0.98, f_vec[0] + 0.18)
                f_vec[1] = min(1.0, f_vec[1] + (contract.vram_req_mb / max(1.0, cap.vram_total_mb)) * 0.4)
                f_vec[3] = f_vec[3] + 1.0
        else:
            f_vec = np.zeros(5, dtype=np.float64)

        pred_exec_ms, sigma_ms = profiler.predict_execution_time_ms(sid, node_id, f_vec, use_ucb=True)
        xfer_ms = profiler.estimate_transmission_time_ms(source_node, node_id, payload_bytes, current_time_s)
        return xfer_ms + pred_exec_ms, sigma_ms

    def _eval_drift_plus_penalty(self,
                                 action: SchedulerAction,
                                 cluster_state: ClusterState,
                                 profiler: OnlineInterferenceProfiler,
                                 node_telemetries: Dict[str, NodeRuntimeTelemetry],
                                 current_time_s: float = 0.0) -> Tuple[float, float, float]:
        """
        Compute objective: Delta Drift + V * Cost(a).
        Negative score indicates profitable action compared to KEEP (score = 0).
        """
        sid = action.service_id
        contract = cluster_state.service_contracts.get(sid) if sid else None
        weight = contract.weight if contract else 1.0
        deadline_ms = contract.deadline_ms if contract else 100.0
        src_origin = cluster_state.service_source_node.get(sid, action.src_node or action.dst_node or "R1")
        if action.stream_id and action.stream_id in cluster_state.service_stream_sources:
            src_origin = cluster_state.service_stream_sources[action.stream_id]
        payload_bytes = cluster_state.service_payload_bytes.get(sid, 256 * 1024)

        z_val = self.Z_f.get(sid, 0.0)
        q_val = self.Q_j.get(sid, 0.0)
        h_val = self.H_j.get(sid, 0.0)

        # 1. Estimate Delta Drift using Online Profiler predictions (exec + link + UCB)
        delta_drift = 0.0

        if action.action_type == ActionType.SCALE_OUT:
            curr_insts = [
                inst for inst in cluster_state.instances.values()
                if inst.service_id == sid and inst.state == InstanceState.READY
            ]
            dst_e2e, _ = self._predict_node_e2e_ms(
                sid, action.dst_node, src_origin, payload_bytes,
                cluster_state, profiler, node_telemetries, current_time_s, add_instance_load=True
            )
            dst_quality = max(0.05, (deadline_ms - dst_e2e) / deadline_ms + 0.65)

            if not curr_insts:
                # Restoring / initially placing an unserved service (including anti-starvation H_j)
                urgency = weight * (6.0 + 1.5 * z_val + 2.0 * q_val + 3.0 * h_val)
                delta_drift = - urgency * dst_quality
            else:
                # Check if affinity streams share an instance (multi-stream contention -> scale out)
                active_streams_on_svc = sum(len(inst.active_stream_bindings) for inst in curr_insts)
                needs_stream_isolation = (
                    contract.routing_mode == RoutingMode.AFFINITY
                    and active_streams_on_svc > len(curr_insts)
                )
                # Only scale out when current replicas are actually overloaded, violating, or need stream isolation
                best_curr_e2e = min(
                    self._predict_node_e2e_ms(
                        sid, inst.node_id, src_origin, payload_bytes,
                        cluster_state, profiler, node_telemetries, current_time_s, add_instance_load=False
                    )[0] + inst.estimated_queue_workload_ms
                    for inst in curr_insts
                )
                curr_util = max(
                    (node_telemetries[inst.node_id].gpu_util if inst.node_id in node_telemetries else 0.0)
                    for inst in curr_insts
                )
                latency_gain = max(0.0, (best_curr_e2e - dst_e2e) / deadline_ms)
                pressure = needs_stream_isolation or (z_val > 1.0) or (q_val >= 2.0) or (best_curr_e2e > 0.72 * deadline_ms) or (curr_util > 0.70)
                if pressure:
                    iso_boost = 4.0 if needs_stream_isolation else 0.0
                    delta_drift = - weight * (
                        iso_boost
                        + max(0.5, z_val) * (1.2 + 2.5 * latency_gain)
                        + max(0.5, q_val) * (1.0 + 1.5 * latency_gain)
                    ) * dst_quality
                else:
                    delta_drift = 0.0

        elif action.action_type == ActionType.MIGRATE:
            src_inst = cluster_state.instances.get(action.target_instance_id) if action.target_instance_id else None
            # Do not migrate an idle replica that carries no load
            if src_inst is not None and src_inst.queue_depth == 0 and not src_inst.active_stream_bindings and z_val < 1.0:
                return 0.0, 0.0, 0.0
            src_e2e, _ = self._predict_node_e2e_ms(
                sid, action.src_node, src_origin, payload_bytes,
                cluster_state, profiler, node_telemetries, current_time_s, add_instance_load=False
            )
            dst_e2e, _ = self._predict_node_e2e_ms(
                sid, action.dst_node, src_origin, payload_bytes,
                cluster_state, profiler, node_telemetries, current_time_s, add_instance_load=True
            )
            src_q_ms = src_inst.estimated_queue_workload_ms if src_inst else 0.0
            # Separate steady-state latency improvement (without transient queue spike) from total improvement
            steady_gain_ms = src_e2e - dst_e2e
            steady_rel_gain = steady_gain_ms / max(20.0, deadline_ms)
            # Only add queue credit when destination is not strictly slower than source in steady state
            raw_gain_ms = steady_gain_ms + (0.25 * src_q_ms if steady_gain_ms >= -2.0 else 0.0)
            rel_gain = raw_gain_ms / max(20.0, deadline_ms)

            src_telem = node_telemetries.get(action.src_node)
            dst_telem = node_telemetries.get(action.dst_node)
            src_u = src_telem.gpu_util if src_telem else 0.5
            dst_u = dst_telem.gpu_util if dst_telem else 0.5
            util_relief = max(0.0, src_u - dst_u)

            # Require genuine steady-state improvement (prevent migrating from fast node to slower node on queue spikes)
            # When V == 0 (zero_penalty_greedy ablation), greedy reacts to instantaneous latency & queue spikes without hysteresis
            if self.V <= 1e-9:
                inst_gain_ms = (src_e2e + 0.5 * src_q_ms) - dst_e2e
                inst_rel_gain = inst_gain_ms / max(20.0, deadline_ms)
                if inst_rel_gain > 0.02:
                    urgency = weight * (max(1.5, z_val) * 3.5 + max(1.0, q_val) * 2.5)
                    delta_drift = - urgency * (inst_rel_gain + 0.3 * util_relief)
                else:
                    delta_drift = 0.0
            else:
                src_stressed = (src_e2e + src_q_ms > 0.72 * deadline_ms) or (src_u > 0.72) or (z_val > 1.5 and src_e2e > 0.60 * deadline_ms)
                if steady_rel_gain > 0.14 and rel_gain > 0.16 and (src_stressed or steady_rel_gain > 0.25):
                    urgency = weight * (max(1.5, z_val) * 3.5 + max(1.0, q_val) * 2.5)
                    delta_drift = - urgency * (rel_gain + 0.3 * util_relief)
                else:
                    delta_drift = 0.0

        elif action.action_type == ActionType.PREEMPT_AND_PLACE:
            dst_e2e, _ = self._predict_node_e2e_ms(
                sid, action.dst_node, src_origin, payload_bytes,
                cluster_state, profiler, node_telemetries, current_time_s, add_instance_load=True
            )
            dst_quality = max(0.05, (deadline_ms - dst_e2e) / deadline_ms + 0.65)
            # If preempting to migrate an existing instance, ensure dst is genuinely faster than src
            if action.src_node is not None:
                src_e2e, _ = self._predict_node_e2e_ms(
                    sid, action.src_node, src_origin, payload_bytes,
                    cluster_state, profiler, node_telemetries, current_time_s, add_instance_load=False
                )
                steady_rel_gain = (src_e2e - dst_e2e) / max(20.0, deadline_ms)
                if steady_rel_gain <= 0.15:
                    return 0.0, 0.0, 0.0
                drift_gain = weight * (max(3.0, z_val) * 3.5 + max(2.0, q_val) * 2.5) * steady_rel_gain
            else:
                # High priority service receives substantial drift reduction when dst is fast enough
                drift_gain = weight * (max(3.0, z_val) * 4.0 + max(2.0, q_val) * 3.0 + 2.0 * h_val) * dst_quality

            # Preempted victims suffer increased starvation H_v
            victim_loss = 0.0
            for vid in action.victim_instance_ids:
                v_inst = cluster_state.instances.get(vid)
                if v_inst:
                    v_sid = v_inst.service_id
                    v_contract = cluster_state.service_contracts[v_sid]
                    v_h = self.H_j.get(v_sid, 0.0)
                    victim_loss += v_contract.weight * (1.0 + v_h) * 1.2

            delta_drift = - max(0.0, drift_gain - victim_loss)

        elif action.action_type == ActionType.SCALE_IN:
            # Reclaiming idle replica: minimal drift impact if queue is empty
            delta_drift = 0.05 * weight

        # 2. Penalty Cost(a)
        penalty_cost = 0.0
        if action.action_type == ActionType.MIGRATE:
            warmup = contract.warmup_time_mean_s if contract else 2.0
            vram_gb = (contract.vram_req_mb / 1024.0) if contract else 2.0
            # Warmup + overlap cost
            penalty_cost = self.c_mig * warmup * vram_gb + self.c_ovl * (warmup * vram_gb * 0.5)

        elif action.action_type == ActionType.SCALE_OUT:
            vram_gb = (contract.vram_req_mb / 1024.0) if contract else 2.0
            warmup = contract.warmup_time_mean_s if contract else 2.0
            penalty_cost = self.c_mig * warmup * 0.5 + self.c_res * vram_gb * 10.0

        elif action.action_type == ActionType.SCALE_IN:
            vram_gb = (contract.vram_req_mb / 1024.0) if contract else 2.0
            # Negative penalty: freeing resident memory gives negative cost (a reward!)
            penalty_cost = - self.c_res * vram_gb * 15.0

        elif action.action_type == ActionType.PREEMPT_AND_PLACE:
            warmup = contract.warmup_time_mean_s if contract else 2.0
            vram_gb = (contract.vram_req_mb / 1024.0) if contract else 2.0
            preempt_cost = 0.0
            for vid in action.victim_instance_ids:
                v_inst = cluster_state.instances.get(vid)
                if v_inst:
                    v_sid = v_inst.service_id
                    v_contract = cluster_state.service_contracts[v_sid]
                    v_h = self.H_j.get(v_sid, 0.0)
                    preempt_cost += v_contract.weight * (1.0 + 0.25 * v_h)
            penalty_cost = self.c_pre * preempt_cost + self.c_mig * warmup * vram_gb

        total_score = delta_drift + self.V * penalty_cost
        return total_score, delta_drift, penalty_cost
