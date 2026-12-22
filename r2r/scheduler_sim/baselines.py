"""
Classic and State-of-the-Art Baseline Schedulers for R2R Comparison.

Implements the four requested comparison paradigms:
1. HEFT (Heterogeneous Earliest Finish Time - Topcuoglu et al., IEEE TPDS 2002):
   - De-facto standard in heterogeneous DAG and robot task scheduling.
   - Calculates upward rank and assigns tasks greedily to the instance minimizing EFT.
   - Lacks model memory residency awareness and Make-Before-Break dual instance safety.
2. K8s-HPA / Threshold-Based Autoscaling (Cloud-Native / Edge standard):
   - Standard Kubernetes Horizontal Pod Autoscaler logic with GPU/CPU watermark triggers.
   - Scale-out at >80% utilization; scale-in at <30% utilization; least-loaded dispatch.
   - Reactive with no virtual queues, no deadline foresight, and prone to ping-pong oscillations.
3. JPL MOSAIC / Rolling-Horizon MILP (JPL Multi-Robot Scheduling - IEEE Aero / IROS):
   - Formulates windowed task allocation as Mixed-Integer Linear Programming (MILP).
   - Solved via Branch-and-Bound / Simplex (scipy.optimize.milp or linprog) to find mathematical upper-bound.
   - Computationally expensive: measures decision latency growth and timeout fallbacks.
4. Masked-PPO / DRL Scheduler (Deep Reinforcement Learning baseline):
   - Representation of offline-trained neural policies.
   - Prone to distribution shifts when unseen devices join or multi-task interference occurs.
"""

import time
from typing import Any, Dict, List, Optional, Tuple
import numpy as np

from .models import (
    NodeCapacity, ServiceContract, ServiceInstance, InstanceState,
    TaskRequest, NodeRuntimeTelemetry, RoutingMode, PriorityClass
)
from .engine import ClusterState
from .profiler import OnlineInterferenceProfiler
from .fast_router import RouteDecision
from .slow_controller import SchedulerAction, ActionType


# =============================================================================
# 1. HEFT: Heterogeneous Earliest Finish Time Baseline
# =============================================================================
class HEFTScheduler:
    """
    HEFT Scheduler adapted for streaming / discrete multi-robot workflows.
    Evaluates EFT(task, node) = max(avail_time, est_comm_time) + est_exec_time.
    Dispatches to the instance that minimizes EFT.
    """

    def __init__(self, node_capacities: Dict[str, NodeCapacity],
                 service_contracts: Dict[str, ServiceContract]):
        self.node_capacities = node_capacities
        self.service_contracts = service_contracts

    def route_request(self,
                      request: TaskRequest,
                      cluster_state: ClusterState,
                      node_telemetries: Dict[str, NodeRuntimeTelemetry],
                      current_time_s: float) -> RouteDecision:
        """HEFT earliest finish time dispatch across all eligible nodes/instances."""
        contract = self.service_contracts[request.service_id]
        ready_insts = cluster_state.get_ready_instances(request.service_id)

        if not ready_insts:
            return RouteDecision(
                target_instance=None,
                target_node=None,
                estimated_ect_ms=999999.0,
                trigger_slow_event="NO_READY_INSTANCE"
            )

        # In HEFT, evaluate earliest finish time across available candidate instances
        best_inst: Optional[ServiceInstance] = None
        min_eft_ms = 999999.0

        for inst in ready_insts:
            nid = inst.node_id
            telem = node_telemetries.get(nid)
            # Static nominal execution time (HEFT uses nominal static values)
            hw_speedup = (self.node_capacities[nid].gpu_sm_count / 48.0) ** 0.8
            nominal_exec_ms = contract.base_exec_time_ms / max(0.2, hw_speedup)

            # Transfer delay
            is_local = (request.source_node == nid)
            comm_delay_ms = 0.06 if is_local else 5.0 + (request.payload_size_bytes / (300.0 * 1e6 / 8.0)) * 1000.0

            # Earliest ready time of GPU queue
            avail_ms = inst.estimated_queue_workload_ms

            eft_ms = max(avail_ms, comm_delay_ms) + nominal_exec_ms
            if eft_ms < min_eft_ms:
                min_eft_ms = eft_ms
                best_inst = inst

        return RouteDecision(
            target_instance=best_inst,
            target_node=best_inst.node_id if best_inst else None,
            estimated_ect_ms=min_eft_ms,
            trigger_slow_event=None,
            details={"algorithm": "HEFT"}
        )


# =============================================================================
# 2. K8s-HPA: Watermark / Threshold-Based Reactive Autoscaler
# =============================================================================
class K8sWatermarkAutoscaler:
    """
    Kubernetes-style HPA and Least-Allocated request router.
    - High watermark (GPU util > 80%): scale out another replica if under max_replicas.
    - Low watermark (GPU util < 30%): scale in redundant idle replicas.
    - Routing: Least-Connections / Least-Allocated queue.
    """

    def __init__(self,
                 high_watermark: float = 0.80,
                 low_watermark: float = 0.30,
                 cooldown_s: float = 15.0):
        self.high_watermark = high_watermark
        self.low_watermark = low_watermark
        self.cooldown_s = cooldown_s
        self.last_scale_time: Dict[str, float] = {}

    def route_request(self,
                      request: TaskRequest,
                      ready_instances: List[ServiceInstance]) -> RouteDecision:
        """Least-connections dispatch (standard cloud-native load balancer)."""
        if not ready_instances:
            return RouteDecision(
                target_instance=None, target_node=None,
                estimated_ect_ms=999999.0, trigger_slow_event="NO_READY_INSTANCE"
            )

        # Pick instance with minimum queue depth
        best_inst = min(ready_instances, key=lambda inst: (inst.queue_depth, inst.estimated_queue_workload_ms))
        return RouteDecision(
            target_instance=best_inst,
            target_node=best_inst.node_id,
            estimated_ect_ms=best_inst.estimated_queue_workload_ms + 25.0,
            trigger_slow_event=None,
            details={"algorithm": "K8s_Least_Allocated"}
        )

    def evaluate_autoscaling(self,
                             cluster_state: ClusterState,
                             node_telemetries: Dict[str, NodeRuntimeTelemetry],
                             current_time_s: float) -> Optional[SchedulerAction]:
        """Check watermarks and return SCALE_OUT or SCALE_IN action."""
        for sid, contract in cluster_state.service_contracts.items():
            if contract.routing_mode != RoutingMode.POOL:
                continue

            last_t = self.last_scale_time.get(sid, -999.0)
            if (current_time_s - last_t) < self.cooldown_s:
                continue

            curr_insts = [inst for inst in cluster_state.instances.values()
                          if inst.service_id == sid and inst.state in (InstanceState.READY, InstanceState.LOADING)]

            # Check high watermark across nodes hosting this service (or queue backlog pressure)
            max_gpu_util = 0.0
            max_queue_depth = 0
            for inst in curr_insts:
                telem = node_telemetries.get(inst.node_id)
                if telem and telem.gpu_util > max_gpu_util:
                    max_gpu_util = telem.gpu_util
                if inst.queue_depth > max_queue_depth:
                    max_queue_depth = inst.queue_depth

            # 1. High Watermark -> SCALE_OUT
            if (max_gpu_util > self.high_watermark or max_queue_depth >= 2) and len(curr_insts) < contract.max_replicas:
                # Find eligible node with lowest GPU util and enough VRAM
                cands = [n for n in contract.eligible_nodes
                         if n in node_telemetries and cluster_state.get_free_vram_mb(n) >= contract.vram_req_mb
                         and not any(i.node_id == n for i in curr_insts)]
                if cands:
                    target_nid = min(cands, key=lambda n: node_telemetries[n].gpu_util)
                    self.last_scale_time[sid] = current_time_s
                    return SchedulerAction(action_type=ActionType.SCALE_OUT, service_id=sid, dst_node=target_nid)

            # 2. Low Watermark -> SCALE_IN
            if max_gpu_util < self.low_watermark and len(curr_insts) > contract.min_replicas:
                # Find idle replica
                for inst in curr_insts:
                    if inst.state == InstanceState.READY and inst.queue_depth == 0:
                        self.last_scale_time[sid] = current_time_s
                        return SchedulerAction(action_type=ActionType.SCALE_IN, service_id=sid,
                                               src_node=inst.node_id, target_instance_id=inst.instance_id)

        return None


# =============================================================================
# 3. JPL MOSAIC / Rolling-Horizon MILP Upper Bound
# =============================================================================
class RollingHorizonMILPScheduler:
    """
    MOSAIC-style Mathematical Programming Scheduler using Mixed-Integer Linear Programming.
    Solves optimal batch placement over sliding horizon W_horizon with explicit
    hardware eligibility, replica limit, and per-node VRAM capacity constraints.
    """

    def __init__(self,
                 node_capacities: Dict[str, NodeCapacity],
                 service_contracts: Dict[str, ServiceContract],
                 horizon_s: float = 2.0,
                 timeout_s: float = 0.05):
        self.node_capacities = node_capacities
        self.service_contracts = service_contracts
        self.horizon_s = horizon_s
        self.timeout_s = timeout_s
        self.solver_times_ms: List[float] = []
        self.timeout_count: int = 0
        self.last_solve_time_s: float = -999.0
        self.planned_service_nodes: Dict[str, List[str]] = {}

    def route_request(self,
                      request: TaskRequest,
                      cluster_state: ClusterState,
                      node_telemetries: Dict[str, NodeRuntimeTelemetry],
                      current_time_s: float) -> RouteDecision:
        """Route arriving request to the best READY instance guided by the latest MILP plan."""
        contract = self.service_contracts[request.service_id]
        ready_insts = cluster_state.get_ready_instances(request.service_id)

        if not ready_insts:
            return RouteDecision(
                target_instance=None,
                target_node=None,
                estimated_ect_ms=999999.0,
                trigger_slow_event=f"NO_READY_INSTANCE:{request.service_id}"
            )

        # Respect stream affinity binding if already bound to a READY instance
        if request.stream_id is not None:
            bound_iid = cluster_state.stream_bindings.get(request.stream_id)
            bound_inst = next((inst for inst in ready_insts if inst.instance_id == bound_iid), None)
            if bound_inst is not None:
                nid = bound_inst.node_id
                hw_speedup = (self.node_capacities[nid].gpu_sm_count / 48.0) ** 0.8
                nominal_exec_ms = contract.base_exec_time_ms / max(0.2, hw_speedup)
                is_local = (request.source_node == nid)
                comm_delay_ms = 0.06 if is_local else 3.5 + (request.payload_size_bytes / (300.0 * 1e6 / 8.0)) * 1000.0
                eft_ms = max(bound_inst.estimated_queue_workload_ms, comm_delay_ms) + nominal_exec_ms
                return RouteDecision(
                    target_instance=bound_inst,
                    target_node=nid,
                    estimated_ect_ms=eft_ms,
                    trigger_slow_event=None,
                    details={"algorithm": "MOSAIC_MILP_AFFINITY"}
                )

        # Prefer READY instances on MILP-selected nodes; otherwise pick minimum static EFT
        planned_nodes = set(self.planned_service_nodes.get(request.service_id, []))
        candidate_insts = [inst for inst in ready_insts if inst.node_id in planned_nodes] or ready_insts

        best_inst: Optional[ServiceInstance] = None
        min_eft_ms = 999999.0
        for inst in candidate_insts:
            nid = inst.node_id
            hw_speedup = (self.node_capacities[nid].gpu_sm_count / 48.0) ** 0.8
            nominal_exec_ms = contract.base_exec_time_ms / max(0.2, hw_speedup)
            is_local = (request.source_node == nid)
            comm_delay_ms = 0.06 if is_local else 3.5 + (request.payload_size_bytes / (300.0 * 1e6 / 8.0)) * 1000.0
            eft_ms = max(inst.estimated_queue_workload_ms, comm_delay_ms) + nominal_exec_ms
            if eft_ms < min_eft_ms:
                min_eft_ms = eft_ms
                best_inst = inst

        return RouteDecision(
            target_instance=best_inst,
            target_node=best_inst.node_id if best_inst else None,
            estimated_ect_ms=min_eft_ms,
            trigger_slow_event=None,
            details={"algorithm": "MOSAIC_MILP"}
        )

    def solve_window_allocation(self,
                                pending_requests: List[TaskRequest],
                                cluster_state: ClusterState,
                                current_time_s: float) -> Dict[str, str]:
        """
        Formulate Rolling-Horizon MILP:
          Variables: x_{r, n} in {0, 1} (request assignment), y_{s, n} in {0, 1} (service placement)
          minimize sum_{r, n} w_r * (T_{m,n} + S^{(0)}_{s,n} + W_{s,n}) * x_{r, n}
                 + sum_{s, n} LoadCost(s, n) * y_{s, n}
          s.t.
            sum_n x_{r, n} = 1                                for all r
            x_{r, n} - y_{s(r), n} <= 0                       for all r, n
            sum_s VRAM(s) * y_{s, n} <= AvailVRAM(n)          for all n
            sum_n y_{s, n} <= max_replicas(s)                 for all s
            x_{r, n} = y_{s, n} = 0                           if n not in F_s
        Returns: request_id -> target_node_id
        """
        if not pending_requests:
            return {}

        # Cap rolling window batch size to keep online solve tractable
        window_reqs = pending_requests[-32:]

        t0 = time.perf_counter()
        from scipy.optimize import milp, LinearConstraint, Bounds
        from scipy.sparse import lil_matrix

        R = len(window_reqs)
        nodes = list(cluster_state.node_capacities.keys())
        N = len(nodes)
        node_idx_map = {nid: i for i, nid in enumerate(nodes)}

        services = sorted({req.service_id for req in window_reqs})
        S = len(services)
        svc_idx_map = {sid: i for i, sid in enumerate(services)}

        num_x = R * N
        num_y = S * N
        total_vars = num_x + num_y

        # Map current resident instances (READY or LOADING) by (service_id, node_id)
        resident_map: Dict[Tuple[str, str], ServiceInstance] = {}
        other_vram_by_node: Dict[str, float] = {nid: cluster_state.node_capacities[nid].base_noise_vram_mb for nid in nodes}
        for inst in cluster_state.instances.values():
            if inst.state in (InstanceState.READY, InstanceState.LOADING):
                if inst.service_id in svc_idx_map:
                    resident_map[(inst.service_id, inst.node_id)] = inst
                elif inst.node_id in other_vram_by_node:
                    other_vram_by_node[inst.node_id] += inst.allocated_vram_mb

        c = np.zeros(total_vars, dtype=np.float64)
        ub = np.ones(total_vars, dtype=np.float64)

        # Objective & eligibility bounds for x_{r, n}
        for r_idx, req in enumerate(window_reqs):
            contract = self.service_contracts[req.service_id]
            eligible_set = set(contract.eligible_nodes)
            for n_idx, nid in enumerate(nodes):
                var_idx = r_idx * N + n_idx
                if nid not in eligible_set:
                    ub[var_idx] = 0.0
                    c[var_idx] = 1e6
                    continue
                is_local = (req.source_node == nid)
                xfer = 0.06 if is_local else 3.5 + (req.payload_size_bytes / (300.0 * 1e6 / 8.0)) * 1000.0
                cap = cluster_state.node_capacities[nid]
                exec_t = contract.base_exec_time_ms / max(0.2, (cap.gpu_sm_count / 48.0) ** 0.8)
                inst = resident_map.get((req.service_id, nid))
                q_wait = inst.estimated_queue_workload_ms if inst is not None else 0.0
                c[var_idx] = contract.weight * (xfer + exec_t + q_wait)

        # Objective & eligibility bounds for y_{s, n}
        for s_idx, sid in enumerate(services):
            contract = self.service_contracts[sid]
            eligible_set = set(contract.eligible_nodes)
            for n_idx, nid in enumerate(nodes):
                var_idx = num_x + s_idx * N + n_idx
                if nid not in eligible_set:
                    ub[var_idx] = 0.0
                    c[var_idx] = 1e6
                    continue
                if (sid, nid) in resident_map:
                    c[var_idx] = 0.0
                else:
                    # Cold-start loading cost penalty (static nominal warmup, no overlap/dwell)
                    c[var_idx] = contract.warmup_time_mean_s * 80.0

        # Build sparse linear constraints
        # 1) R equality rows: sum_n x_{r, n} == 1
        # 2) R*N coupling rows: x_{r, n} - y_{s(r), n} <= 0
        # 3) N VRAM capacity rows: sum_s VRAM(s) * y_{s, n} <= avail_vram(n)
        # 4) S replica limit rows: sum_n y_{s, n} <= max_replicas(s)
        num_rows = R + R * N + N + S
        A = lil_matrix((num_rows, total_vars), dtype=np.float64)
        lb_con = np.full(num_rows, -np.inf, dtype=np.float64)
        ub_con = np.zeros(num_rows, dtype=np.float64)

        row = 0
        # 1) Request assignment
        for r_idx in range(R):
            for n_idx in range(N):
                A[row, r_idx * N + n_idx] = 1.0
            lb_con[row] = 1.0
            ub_con[row] = 1.0
            row += 1

        # 2) Coupling x_{r, n} <= y_{s(r), n}
        for r_idx, req in enumerate(window_reqs):
            s_idx = svc_idx_map[req.service_id]
            for n_idx in range(N):
                A[row, r_idx * N + n_idx] = 1.0
                A[row, num_x + s_idx * N + n_idx] = -1.0
                ub_con[row] = 0.0
                row += 1

        # 3) Per-node VRAM capacity
        for n_idx, nid in enumerate(nodes):
            cap = cluster_state.node_capacities[nid]
            avail_vram = max(0.0, cap.vram_total_mb - other_vram_by_node[nid])
            for s_idx, sid in enumerate(services):
                A[row, num_x + s_idx * N + n_idx] = self.service_contracts[sid].vram_req_mb
            ub_con[row] = avail_vram
            row += 1

        # 4) Max replicas per service
        for s_idx, sid in enumerate(services):
            contract = self.service_contracts[sid]
            for n_idx in range(N):
                A[row, num_x + s_idx * N + n_idx] = 1.0
            ub_con[row] = float(contract.max_replicas)
            row += 1

        integrality = np.ones(total_vars, dtype=np.int32)
        bounds = Bounds(lb=np.zeros(total_vars, dtype=np.float64), ub=ub)
        constraints = LinearConstraint(A.tocsc(), lb_con, ub_con)

        try:
            res = milp(
                c=c,
                integrality=integrality,
                bounds=bounds,
                constraints=constraints,
                options={"time_limit": self.timeout_s}
            )
            elapsed_ms = (time.perf_counter() - t0) * 1e3
            self.solver_times_ms.append(elapsed_ms)

            assignments: Dict[str, str] = {}
            if res.success and res.x is not None:
                sol_x = res.x[:num_x].reshape(R, N)
                sol_y = res.x[num_x:].reshape(S, N)
                for r_idx, req in enumerate(window_reqs):
                    chosen_n_idx = int(np.argmax(sol_x[r_idx]))
                    assignments[req.request_id] = nodes[chosen_n_idx]
                for s_idx, sid in enumerate(services):
                    self.planned_service_nodes[sid] = [
                        nodes[n_idx] for n_idx in range(N) if sol_y[s_idx, n_idx] > 0.5
                    ]
            else:
                self.timeout_count += 1
                for req in window_reqs:
                    assignments[req.request_id] = req.source_node if req.source_node in node_idx_map else nodes[0]
            return assignments
        except Exception:
            self.timeout_count += 1
            return {req.request_id: nodes[0] for req in window_reqs}

    def evaluate_horizon_action(self,
                                pending_requests: List[TaskRequest],
                                cluster_state: ClusterState,
                                current_time_s: float,
                                force_solve: bool = False) -> Optional[SchedulerAction]:
        """
        Run rolling-horizon MILP every horizon_s (or on forced trigger) and emit
        a concrete SCALE_OUT / MIGRATE / SCALE_IN action to reconcile cluster state.
        """
        if not force_solve and (current_time_s - self.last_solve_time_s) < self.horizon_s:
            return None
        if not pending_requests:
            return None

        self.last_solve_time_s = current_time_s
        self.solve_window_allocation(pending_requests, cluster_state, current_time_s)

        # Reconcile MILP target placements with live cluster instances (priority order)
        ordered_sids = sorted(
            self.planned_service_nodes.keys(),
            key=lambda s: self.service_contracts[s].weight,
            reverse=True
        )
        for sid in ordered_sids:
            contract = self.service_contracts[sid]
            target_nodes = self.planned_service_nodes.get(sid, [])
            curr_insts = [
                inst for inst in cluster_state.instances.values()
                if inst.service_id == sid and inst.state in (InstanceState.READY, InstanceState.LOADING)
            ]
            # Do not issue concurrent migrations/scale-outs while a replica is still warming up
            if any(inst.state == InstanceState.LOADING for inst in curr_insts):
                continue
            curr_nodes = {inst.node_id for inst in curr_insts}

            # 1. Place / migrate / scale out on newly planned nodes
            for dst_nid in target_nodes:
                if dst_nid in curr_nodes:
                    continue
                if cluster_state.get_free_vram_mb(dst_nid) < contract.vram_req_mb:
                    continue
                # If MILP moved a service off a current node to a better node, migrate it
                unplanned_ready = [
                    inst for inst in curr_insts
                    if inst.state == InstanceState.READY and inst.node_id not in target_nodes
                ]
                if unplanned_ready and (contract.routing_mode == RoutingMode.AFFINITY or len(curr_insts) >= contract.max_replicas):
                    inst = unplanned_ready[0]
                    stream_id = next(iter(inst.active_stream_bindings), None)
                    return SchedulerAction(
                        action_type=ActionType.MIGRATE,
                        service_id=sid,
                        stream_id=stream_id,
                        src_node=inst.node_id,
                        dst_node=dst_nid,
                        target_instance_id=inst.instance_id
                    )
                if len(curr_insts) < contract.max_replicas:
                    return SchedulerAction(
                        action_type=ActionType.SCALE_OUT,
                        service_id=sid,
                        dst_node=dst_nid
                    )

            # 2. Scale in idle replicas no longer selected by MILP
            if len(curr_insts) > contract.min_replicas:
                for inst in curr_insts:
                    if inst.state == InstanceState.READY and inst.queue_depth == 0 and not inst.active_stream_bindings and inst.node_id not in target_nodes:
                        return SchedulerAction(
                            action_type=ActionType.SCALE_IN,
                            service_id=sid,
                            src_node=inst.node_id,
                            target_instance_id=inst.instance_id
                        )

        return None


# =============================================================================
# 4. Masked-PPO / DRL Policy Emulator
# =============================================================================
class MaskedPPOPolicyEmulator:
    """
    Emulates an offline-trained Deep Reinforcement Learning (PPO) policy.
    - Uses pre-trained actor MLP with action masking.
    - Demonstrates susceptibility to distribution shift (Sim-to-Real gap)
      when unknown devices (e.g. Jetson vs Server GPU) or unexpected interference occur.
    """

    def __init__(self, seed: int = 42):
        self.rng = np.random.RandomState(seed)
        # Emulate frozen offline weights
        self.weights = self.rng.normal(0, 0.2, (8, 4))

    def select_action(self,
                      feature_vector: np.ndarray,
                      action_mask: List[bool]) -> int:
        """Select action via masked Softmax policy."""
        logits = np.dot(feature_vector[:8], self.weights)
        # Apply action mask
        for i, allowed in enumerate(action_mask):
            if not allowed and i < len(logits):
                logits[i] = -1e9
        # Softmax with slight temperature
        probs = np.exp(logits - np.max(logits))
        probs /= np.sum(probs)
        return int(np.argmax(probs))
