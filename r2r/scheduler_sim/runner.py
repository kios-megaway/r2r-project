"""
High-Fidelity Discrete-Event Simulation Runner and Baseline Schedulers.

Directly implements Section 4.4 of scheduler-design-handoff.md:
Baseline Policies:
1. 'r2r_lyapunov': Full R2R Dual-Timescale Lyapunov + Online RLS Profiler + Preemption
2. 'static_placement': Static fixed deployment, never migrates or scales
3. 'reactive_telemetry': Threshold-based reactive migration and scaling based on instantaneous CPU/GPU
4. 'static_profile_lyapunov': Lyapunov control with RLS turned off (uses cold anchors only)
5. 'zero_penalty_greedy': V = 0, ignores migration/overlap cost (measures ping-pong thrashing)
6. 'no_preemption': Lyapunov without PREEMPT_AND_PLACE (bursty high-prio tasks must wait)
"""

import heapq
import time
from typing import Any, Dict, List, Optional, Set, Tuple
import numpy as np

from .models import (
    NodeCapacity, ServiceContract, ServiceInstance, InstanceState,
    TaskRequest, NodeRuntimeTelemetry, DirectedLinkTelemetry, RoutingMode
)
from .engine import SimEvent, EventType, ClusterState
from .environment import TruePhysicsEnvironment
from .profiler import OnlineInterferenceProfiler
from .fast_router import FastTimescaleRouter, RouteDecision
from .slow_controller import SlowTimescaleLyapunovController, SchedulerAction, ActionType
from .metrics import SimulationMetrics, compute_simulation_metrics
from .baselines import HEFTScheduler, K8sWatermarkAutoscaler, RollingHorizonMILPScheduler


class SimulationRunner:
    """Executes discrete event simulations under identical exogenous arrival traces."""

    def __init__(self,
                 node_capacities: Dict[str, NodeCapacity],
                 service_contracts: Dict[str, ServiceContract],
                 policy_name: str = "r2r_lyapunov",
                 policy_params: Optional[Dict[str, Any]] = None,
                 seed: int = 42):
        self.node_capacities = node_capacities
        self.service_contracts = service_contracts
        self.policy_name = policy_name
        self.policy_params = policy_params or {}
        self.seed = seed

        # Core components
        self.physics = TruePhysicsEnvironment(self.node_capacities, seed=seed)
        self.cluster_state = ClusterState(self.node_capacities, self.service_contracts)

        # Policy setup
        self._init_policy_components()

        # Event Queue
        self.event_queue: List[SimEvent] = []
        self.current_time_s: float = 0.0

        # Telemetry cache
        self.node_telemetries: Dict[str, NodeRuntimeTelemetry] = {}
        self._update_all_telemetries(0.0)

        # Logs and metrics collection
        self.completed_requests: List[TaskRequest] = []
        self.recent_completed_for_slow_tick: List[TaskRequest] = []
        self.recent_arrivals_for_milp: List[TaskRequest] = []
        self.profiler_errors_ms: List[float] = []
        self.fast_latencies_us: List[float] = []
        self.slow_latencies_ms: List[float] = []
        self._instance_seq: int = 0

    def _next_instance_id(self, sid: str, dst: str) -> str:
        self._instance_seq += 1
        return f"inst_{sid}_{dst}_{int(self.current_time_s * 1000)}_{self._instance_seq}"

    def _init_policy_components(self):
        # 1. Profiler
        kappa_ucb = self.policy_params.get("kappa_ucb", 0.3)
        enable_rls = (self.policy_name != "static_profile_lyapunov")
        if not enable_rls:
            kappa_ucb = 0.0  # Disable uncertainty / RLS adaptation completely
        self.profiler = OnlineInterferenceProfiler(
            forgetting_factor=self.policy_params.get("lambda_rls", 0.98),
            kappa_ucb=kappa_ucb,
            enable_rls=enable_rls
        )

        # Register hardware-calibrated cold anchors S^{(0)}_{j,n}
        for sid, contract in self.service_contracts.items():
            for nid, cap in self.node_capacities.items():
                hw_speedup = (cap.gpu_sm_count / 48.0) ** 0.8
                anchor_ms = contract.base_exec_time_ms / max(0.2, hw_speedup)
                self.profiler.register_cold_anchor(sid, nid, anchor_ms)

        # 2. Fast Router & Baselines
        self.fast_router = FastTimescaleRouter()
        self.heft_scheduler = HEFTScheduler(self.node_capacities, self.service_contracts)
        self.k8s_autoscaler = K8sWatermarkAutoscaler()
        self.milp_scheduler = RollingHorizonMILPScheduler(self.node_capacities, self.service_contracts)

        # 3. Slow Controller
        v_param = self.policy_params.get("V", 10.0)
        dwell_param = self.policy_params.get("dwell_s", 10.0)
        if self.policy_name == "zero_penalty_greedy":
            v_param = 0.0  # Zero penalty
            dwell_param = 0.0  # Disable hysteresis dwell time to evaluate pure greedy thrashing

        self.slow_controller = SlowTimescaleLyapunovController(
            V_parameter=v_param,
            cooldown_s=self.policy_params.get("cooldown_s", 20.0),
            dwell_s=dwell_param
        )
        self.slow_controller.init_queues(self.service_contracts)

    def _schedule_event(self, timestamp_s: float, event_type: EventType, payload: Any = None, priority: int = 10):
        heapq.heappush(self.event_queue, SimEvent(timestamp_s=timestamp_s, event_type=event_type, payload=payload, priority=priority))

    def setup_initial_instances(self, initial_placements: Dict[str, List[str]]):
        """Place initial instances in READY state before t=0."""
        iid_counter = 0
        for sid, node_list in initial_placements.items():
            for nid in node_list:
                iid = f"inst_{sid}_{nid}_{iid_counter}"
                iid_counter += 1
                self.cluster_state.allocate_instance(
                    instance_id=iid,
                    service_id=sid,
                    node_id=nid,
                    current_time_s=0.0,
                    initial_state=InstanceState.READY
                )

    def _update_all_telemetries(self, current_time_s: float):
        """Update node telemetries based on active workloads and queue backlog."""
        # Calculate active node GPU utils using both busy instances and remaining queue duty cycle
        gpu_utils: Dict[str, float] = {}
        for nid in self.node_capacities:
            insts = [self.cluster_state.instances[iid] for iid in self.cluster_state.node_instances.get(nid, [])]
            util = 0.08  # Base idle system/driver GPU overhead
            for inst in insts:
                if inst.queue_depth > 0:
                    contract = self.service_contracts[inst.service_id]
                    rem_ms = max(
                        inst.estimated_queue_workload_ms,
                        max(0.0, (inst.next_available_time_s - current_time_s) * 1000.0)
                    )
                    # Duty cycle ratio relative to deadline budget + queue depth saturation
                    duty_ratio = min(1.0, rem_ms / max(50.0, contract.deadline_ms))
                    inst_load = 0.25 + 0.35 * duty_ratio + min(0.32, 0.10 * max(0, inst.queue_depth - 1))
                    util += inst_load
                elif inst.state == InstanceState.LOADING:
                    util += 0.12
                else:
                    util += 0.03
            gpu_utils[nid] = min(0.98, util)

        self.physics.update_node_thermals(current_time_s, dt_s=0.5, node_gpu_utils=gpu_utils)

        # Feed live directional link telemetry into Online Profiler (EWMA link estimator)
        node_ids = list(self.node_capacities.keys())
        for src in node_ids:
            for dst in node_ids:
                if src == dst:
                    continue
                link_telem = self.physics.get_effective_link(src, dst, current_time_s)
                self.profiler.update_link_telemetry(link_telem)

        for nid, cap in self.node_capacities.items():
            insts = [self.cluster_state.instances[iid] for iid in self.cluster_state.node_instances.get(nid, [])]
            vram_used = self.cluster_state.node_vram_used_mb[nid]
            gpu_u = gpu_utils[nid]
            temp = self.physics.node_temperatures[nid]

            self.node_telemetries[nid] = NodeRuntimeTelemetry(
                node_id=nid,
                timestamp_s=current_time_s,
                gpu_util=gpu_u,
                cpu_util=min(0.95, gpu_u * 0.7 + 0.1),
                vram_used_mb=vram_used,
                vram_total_mb=cap.vram_total_mb,
                vram_bandwidth_proxy=min(1.0, (vram_used / cap.vram_total_mb) * gpu_u * 1.2),
                temperature_c=temp,
                active_instance_count=len(insts)
            )

    def run(self, requests: List[TaskRequest], end_time_s: Optional[float] = None) -> SimulationMetrics:
        """Run the full DES loop until all events complete or end_time_s."""
        # Enqueue exogenous arrivals
        for req in requests:
            self._schedule_event(req.release_time_s, EventType.REQUEST_ARRIVE, payload=req, priority=5)

        # Periodic events
        self._schedule_event(0.5, EventType.TELEMETRY_SAMPLE, priority=20)
        self._schedule_event(1.0, EventType.SLOW_TIMESCALE_TICK, priority=15)

        last_req_t = max(r.release_time_s for r in requests) if requests else 0.0
        sim_limit_s = end_time_s if end_time_s is not None else (last_req_t + 10.0)

        # local list replaced by self.recent_completed_for_slow_tick

        while self.event_queue:
            evt = heapq.heappop(self.event_queue)
            self.current_time_s = evt.timestamp_s

            if self.current_time_s > sim_limit_s:
                break

            # Dispatch event
            if evt.event_type == EventType.REQUEST_ARRIVE:
                req: TaskRequest = evt.payload
                self._handle_request_arrive(req)

            elif evt.event_type == EventType.REQUEST_COMPLETE:
                req_done, inst_id, req_f_vec = evt.payload
                self._handle_request_complete(req_done, inst_id, req_f_vec)
                self.recent_completed_for_slow_tick.append(req_done)

            elif evt.event_type == EventType.INSTANCE_READY:
                inst_id = evt.payload
                self._handle_instance_ready(inst_id)

            elif evt.event_type == EventType.DRAIN_COMPLETE:
                old_inst_id = evt.payload
                self._handle_drain_complete(old_inst_id)

            elif evt.event_type == EventType.TELEMETRY_SAMPLE:
                self._update_all_telemetries(self.current_time_s)
                # Reschedule next sample in 0.5s
                self._schedule_event(self.current_time_s + 0.5, EventType.TELEMETRY_SAMPLE, priority=20)

            elif evt.event_type == EventType.SLOW_TIMESCALE_TICK:
                self._handle_slow_tick("PERIODIC_TICK", self.recent_completed_for_slow_tick)
                self.recent_completed_for_slow_tick.clear()
                self._schedule_event(self.current_time_s + 1.0, EventType.SLOW_TIMESCALE_TICK, priority=15)

            elif evt.event_type == EventType.CUSTOM_ACTION:
                action_name, payload = evt.payload
                if action_name == "NODE_JOIN":
                    new_node: NodeCapacity = payload
                    self.physics.register_dynamic_node(new_node)
                    self.node_capacities[new_node.node_id] = new_node
                    self.cluster_state.node_capacities[new_node.node_id] = new_node
                    self.cluster_state.node_instances[new_node.node_id] = []
                    self.cluster_state.node_vram_used_mb[new_node.node_id] = new_node.base_noise_vram_mb
                    self.cluster_state.node_peak_vram_mb[new_node.node_id] = new_node.base_noise_vram_mb
                    # Register hardware-calibrated profiler cold anchors for the new node
                    hw_speedup = (new_node.gpu_sm_count / 48.0) ** 0.8
                    for sid, contract in self.service_contracts.items():
                        anchor_ms = contract.base_exec_time_ms / max(0.2, hw_speedup)
                        self.profiler.register_cold_anchor(sid, new_node.node_id, anchor_ms)
                    self._update_all_telemetries(self.current_time_s)
                elif action_name == "SWITCH_TRAFFIC":
                    callback = payload
                    callback()

        # Mark incompleted requests
        for req in requests:
            if req.completion_time_s is None and not req.is_dropped:
                req.is_dropped = True
                req.drop_reason = "SIMULATION_ENDED_IN_FLIGHT"

        return compute_simulation_metrics(
            requests=requests,
            migrations_log=self.cluster_state.migrations_log,
            preemptions_log=self.cluster_state.preemptions_log,
            scale_events_log=self.cluster_state.scaling_log,
            profiler_errors_ms=self.profiler_errors_ms,
            fast_latencies_us=self.fast_latencies_us,
            slow_latencies_ms=self.slow_latencies_ms,
            node_peak_vram=self.cluster_state.node_peak_vram_mb,
            oom_count=self.cluster_state.oom_violation_count,
            service_starvation_s=self.cluster_state.service_starvation_s
        )

    def _handle_request_arrive(self, req: TaskRequest):
        t0 = time.perf_counter()
        self.cluster_state.record_request_origin(
            service_id=req.service_id,
            source_node=req.source_node,
            payload_bytes=req.payload_size_bytes,
            current_time_s=self.current_time_s,
            stream_id=req.stream_id
        )
        ready_insts = self.cluster_state.get_ready_instances(req.service_id)
        if self.policy_name == "mosaic_milp":
            self.recent_arrivals_for_milp.append(req)
            if len(self.recent_arrivals_for_milp) > 64:
                self.recent_arrivals_for_milp = self.recent_arrivals_for_milp[-64:]

        if self.policy_name == "heft":
            decision = self.heft_scheduler.route_request(
                request=req,
                cluster_state=self.cluster_state,
                node_telemetries=self.node_telemetries,
                current_time_s=self.current_time_s
            )
        elif self.policy_name == "static_placement":
            # Static Placement baseline: fixed affinity or round-robin across initial replicas (no EFT/load balancing)
            if not ready_insts:
                decision = RouteDecision(target_instance=None, target_node=None, estimated_ect_ms=999999.0)
            elif req.stream_id is not None and req.stream_id in self.cluster_state.stream_bindings:
                bound_iid = self.cluster_state.stream_bindings[req.stream_id]
                b_inst = next((i for i in ready_insts if i.instance_id == bound_iid), ready_insts[0])
                decision = RouteDecision(target_instance=b_inst, target_node=b_inst.node_id, estimated_ect_ms=b_inst.estimated_queue_workload_ms)
            else:
                rr_idx = len(self.fast_latencies_us) % len(ready_insts)
                chosen = ready_insts[rr_idx]
                decision = RouteDecision(target_instance=chosen, target_node=chosen.node_id, estimated_ect_ms=chosen.estimated_queue_workload_ms)
        elif self.policy_name == "k8s_autoscaler":
            decision = self.k8s_autoscaler.route_request(
                request=req,
                ready_instances=ready_insts
            )
        elif self.policy_name == "mosaic_milp":
            decision = self.milp_scheduler.route_request(
                request=req,
                cluster_state=self.cluster_state,
                node_telemetries=self.node_telemetries,
                current_time_s=self.current_time_s
            )
        else:
            decision = self.fast_router.route_request(
                request=req,
                ready_instances=ready_insts,
                stream_bindings=self.cluster_state.stream_bindings,
                profiler=self.profiler,
                node_telemetries=self.node_telemetries,
                current_time_s=self.current_time_s
            )
        self.fast_latencies_us.append((time.perf_counter() - t0) * 1e6)

        target_inst = decision.target_instance
        if target_inst is None:
            # Drop request: no instance available -> trigger slow controller placement/preemption
            req.is_dropped = True
            req.drop_reason = "NO_READY_INSTANCE"
            if self.policy_name != "static_placement":
                self._handle_slow_tick(f"NO_READY_INSTANCE:{req.service_id}", self.recent_completed_for_slow_tick)
                self.recent_completed_for_slow_tick.clear()
            return

        # Bind stream if affinity mode
        if req.stream_id and req.stream_id not in self.cluster_state.stream_bindings:
            self.cluster_state.stream_bindings[req.stream_id] = target_inst.instance_id
            target_inst.active_stream_bindings.add(req.stream_id)
        elif req.stream_id and req.stream_id in self.cluster_state.stream_bindings:
            # If affinity stream was bound to an instance that now shares multiple streams and an idle
            # READY replica of the same service is available, rebalance this stream to the free replica
            bound_iid = self.cluster_state.stream_bindings[req.stream_id]
            bound_inst = self.cluster_state.instances.get(bound_iid)
            if (bound_inst is not None
                    and len(bound_inst.active_stream_bindings) > 1
                    and target_inst.instance_id == bound_iid):
                free_replica = next(
                    (inst for inst in ready_insts
                     if inst.instance_id != bound_iid and len(inst.active_stream_bindings) == 0),
                    None
                )
                if free_replica is not None:
                    bound_inst.active_stream_bindings.discard(req.stream_id)
                    self.cluster_state.stream_bindings[req.stream_id] = free_replica.instance_id
                    free_replica.active_stream_bindings.add(req.stream_id)
                    target_inst = free_replica

        req.routed_instance_id = target_inst.instance_id
        req.routed_node_id = target_inst.node_id

        # Calculate endogenous timings
        node_telem = self.node_telemetries[target_inst.node_id]

        # True execution delay from physics
        true_exec_ms = self.physics.compute_true_execution_time_ms(
            service_id=req.service_id,
            node_id=target_inst.node_id,
            base_exec_ms=self.service_contracts[req.service_id].base_exec_time_ms,
            gpu_util=node_telem.gpu_util,
            vram_bw_proxy=node_telem.vram_bandwidth_proxy,
            cpu_util=node_telem.cpu_util,
            active_instances=node_telem.active_instance_count
        )
        # True network transmission delay
        true_xfer_ms = self.physics.calculate_transmission_time_ms(
            src=req.source_node,
            dst=target_inst.node_id,
            payload_bytes=req.payload_size_bytes,
            current_time_s=self.current_time_s
        )

        # C_v = max(r, R_v, A_v, r + T_{m,n}) + \hat{S}_{v,n} (Section 2.3 Eq. 3)
        arrival_at_node_s = self.current_time_s + (true_xfer_ms / 1000.0)
        start_exec_s = max(arrival_at_node_s, target_inst.next_available_time_s)
        finish_exec_s = start_exec_s + (true_exec_ms / 1000.0)

        # Update instance execution pipeline state
        target_inst.next_available_time_s = finish_exec_s
        target_inst.queue_depth += 1
        target_inst.estimated_queue_workload_ms += true_exec_ms
        target_inst.idle_since_s = None
        target_inst.last_active_s = self.current_time_s

        req.start_time_s = start_exec_s
        req.actual_exec_duration_ms = true_exec_ms
        # Record feature snapshot at dispatch time so RLS observes the exact load features
        # that produced true_exec_ms (no telemetry-lag mismatch)
        req_f_vec = self._compute_execution_feature_vec(target_inst.node_id)

        self._schedule_event(
            timestamp_s=finish_exec_s,
            event_type=EventType.REQUEST_COMPLETE,
            payload=(req, target_inst.instance_id, req_f_vec),
            priority=8
        )

        # Fast router triggered slow event?
        if decision.trigger_slow_event and self.policy_name != "static_placement":
            # Throttle slow tick triggers to at most once per 0.5s to allow actions to materialize
            if self.current_time_s - self.slow_controller.last_decision_time_s >= 0.5:
                self._handle_slow_tick(decision.trigger_slow_event, self.recent_completed_for_slow_tick)
                self.recent_completed_for_slow_tick.clear()

    def _handle_request_complete(self, req: TaskRequest, instance_id: str, req_f_vec: Optional[np.ndarray] = None):
        req.completion_time_s = self.current_time_s
        self.completed_requests.append(req)

        inst = self.cluster_state.instances.get(instance_id)
        if inst:
            inst.queue_depth = max(0, inst.queue_depth - 1)
            # Accurate estimated queue workload remaining
            inst.estimated_queue_workload_ms = max(0.0, (inst.next_available_time_s - self.current_time_s) * 1000.0)
            if inst.queue_depth == 0:
                inst.idle_since_s = self.current_time_s
                inst.estimated_queue_workload_ms = 0.0

            # Online Profiler RLS update (and error tracking for static_profile_lyapunov ablation)
            if self.policy_name in ("r2r_lyapunov", "static_profile_lyapunov", "reactive_telemetry", "zero_penalty_greedy", "no_preemption"):
                actual_exec_ms = req.actual_exec_duration_ms if req.actual_exec_duration_ms is not None else (self.service_contracts[req.service_id].base_exec_time_ms)
                f_vec = req_f_vec if req_f_vec is not None else self._compute_execution_feature_vec(inst.node_id)

                pred_ms, _ = self.profiler.predict_execution_time_ms(req.service_id, inst.node_id, f_vec, use_ucb=False)
                self.profiler_errors_ms.append(actual_exec_ms - pred_ms)

                # RLS update (no-op when enable_rls=False)
                self.profiler.update_rls_observation(req.service_id, inst.node_id, f_vec, actual_exec_ms)

    def _handle_instance_ready(self, instance_id: str):
        inst = self.cluster_state.instances.get(instance_id)
        if inst and inst.state == InstanceState.LOADING:
            inst.state = InstanceState.READY
            inst.ready_at_s = self.current_time_s
            inst.idle_since_s = self.current_time_s

    def _handle_drain_complete(self, old_instance_id: str):
        self.cluster_state.release_instance(old_instance_id)

    def _handle_slow_tick(self, trigger_reason: str, recent_completed: List[TaskRequest]):
        if self.policy_name == "static_placement":
            return

        t0 = time.perf_counter()

        # 1. Reactive telemetry baseline logic
        if self.policy_name == "reactive_telemetry":
            self._handle_reactive_policy_step()
            self.slow_latencies_ms.append((time.perf_counter() - t0) * 1e3)
            return
        elif self.policy_name == "k8s_autoscaler":
            action = self.k8s_autoscaler.evaluate_autoscaling(
                self.cluster_state, self.node_telemetries, self.current_time_s
            )
            self.slow_latencies_ms.append((time.perf_counter() - t0) * 1e3)
            if action:
                self._dispatch_action(action)
            return
        elif self.policy_name == "mosaic_milp":
            force_solve = trigger_reason.startswith("NO_READY_INSTANCE")
            window_reqs = [
                r for r in self.recent_arrivals_for_milp
                if (self.current_time_s - r.release_time_s) <= self.milp_scheduler.horizon_s
            ]
            action = self.milp_scheduler.evaluate_horizon_action(
                pending_requests=window_reqs,
                cluster_state=self.cluster_state,
                current_time_s=self.current_time_s,
                force_solve=force_solve
            )
            if self.milp_scheduler.solver_times_ms:
                self.slow_latencies_ms.append(self.milp_scheduler.solver_times_ms[-1])
            if action:
                self._dispatch_action(action)
            return
        elif self.policy_name == "heft":
            # HEFT is static topology, does not dynamically scale or migrate
            return

        # 2. Lyapunov Controller logic (r2r_lyapunov, static_profile_lyapunov, zero_penalty_greedy, no_preemption)
        self.slow_controller.update_virtual_queues(self.cluster_state, self.current_time_s, recent_completed)

        action = self.slow_controller.select_action(
            event_trigger=trigger_reason,
            cluster_state=self.cluster_state,
            profiler=self.profiler,
            node_telemetries=self.node_telemetries,
            current_time_s=self.current_time_s
        )
        if self.policy_name == "no_preemption" and action.action_type == ActionType.PREEMPT_AND_PLACE:
            action = SchedulerAction(action_type=ActionType.KEEP)
        self.slow_latencies_ms.append((time.perf_counter() - t0) * 1e3)

        if action.action_type == ActionType.KEEP:
            return

        # Execute Action (with revalidation check)
        self._dispatch_action(action)

    def _compute_execution_feature_vec(self, node_id: str) -> np.ndarray:
        node_telem = self.node_telemetries.get(node_id)
        cap = self.node_capacities.get(node_id)
        if node_telem and cap:
            return node_telem.feature_vector(thermal_th=cap.thermal_threshold_c)
        return np.zeros(5, dtype=np.float64)

    def _dispatch_action(self, action: SchedulerAction):
        sid = action.service_id
        contract = self.service_contracts[sid]

        # Stateful handoff overhead on target switch (Section 4.1: 20-150 ms serialization + state transfer)
        # During migration switch, the target instance experiences a brief state-import pause,
        # and while loading, concurrent VRAM/PCIe weight loading slows co-located jobs slightly.
        handoff_overhead_s = 0.08 if contract.stateful_handoff else 0.02

        if action.action_type == ActionType.SCALE_OUT:
            dst = action.dst_node
            new_iid = self._next_instance_id(sid, dst)
            # Allocate LOADING instance
            inst = self.cluster_state.allocate_instance(new_iid, sid, dst, self.current_time_s, InstanceState.LOADING)
            self.cluster_state.record_action(sid, dst, self.current_time_s)
            self.cluster_state.scaling_log.append({
                "action": "SCALE_OUT", "service_id": sid, "dst": dst, "timestamp_s": self.current_time_s
            })
            # Schedule warm up completion
            warmup_s = max(0.5, self.physics.rng.normal(contract.warmup_time_mean_s, contract.warmup_time_std_s))
            self._schedule_event(self.current_time_s + warmup_s, EventType.INSTANCE_READY, payload=new_iid, priority=4)

        elif action.action_type == ActionType.SCALE_IN:
            target_iid = action.target_instance_id
            inst = self.cluster_state.instances.get(target_iid)
            if inst:
                inst.state = InstanceState.DRAINING
                self.cluster_state.record_action(sid, inst.node_id, self.current_time_s)
                self.cluster_state.scaling_log.append({
                    "action": "SCALE_IN", "service_id": sid, "src": inst.node_id, "timestamp_s": self.current_time_s
                })
                # Reclaim immediately or after brief drain
                self._schedule_event(self.current_time_s + 0.1, EventType.DRAIN_COMPLETE, payload=target_iid, priority=12)

        elif action.action_type == ActionType.MIGRATE:
            # Make-Before-Break Migration (Section 3.4)
            src = action.src_node
            dst = action.dst_node
            old_iid = action.target_instance_id
            old_inst = self.cluster_state.instances.get(old_iid)
            if not old_inst:
                return

            new_iid = self._next_instance_id(sid, dst)
            self.cluster_state.allocate_instance(new_iid, sid, dst, self.current_time_s, InstanceState.LOADING)
            self.cluster_state.record_action(sid, dst, self.current_time_s)
            self.cluster_state.record_action(sid, src, self.current_time_s)

            self.cluster_state.migrations_log.append({
                "service_id": sid, "stream_id": action.stream_id,
                "src": src, "dst": dst, "timestamp_s": self.current_time_s
            })

            warmup_s = max(0.5, self.physics.rng.normal(contract.warmup_time_mean_s, contract.warmup_time_std_s))

            # Step 1: Target instance ready
            self._schedule_event(self.current_time_s + warmup_s, EventType.INSTANCE_READY, payload=new_iid, priority=4)

            # Step 2: Switch traffic and re-bind streams immediately after target is ready
            def on_migration_switch(new_id=new_iid, old_id=old_iid, pause_s=handoff_overhead_s):
                o_inst = self.cluster_state.instances.get(old_id)
                n_inst = self.cluster_state.instances.get(new_id)
                if o_inst:
                    o_inst.state = InstanceState.DRAINING
                # Re-bind streams to new instance & account for state import sync pause (Section 4.1)
                streams = [s for s, i in self.cluster_state.stream_bindings.items() if i == old_id]
                for s in streams:
                    self.cluster_state.stream_bindings[s] = new_id
                    if n_inst:
                        n_inst.active_stream_bindings.add(s)
                if n_inst:
                    n_inst.next_available_time_s = max(n_inst.next_available_time_s, self.current_time_s + pause_s)
                # Step 3: Drain and release old instance after in-flight requests finish
                self._schedule_event(self.current_time_s + 0.5, EventType.DRAIN_COMPLETE, payload=old_id, priority=12)

            self._schedule_event(self.current_time_s + warmup_s + 0.001, EventType.CUSTOM_ACTION,
                                payload=("SWITCH_TRAFFIC", on_migration_switch), priority=6)

        elif action.action_type == ActionType.PREEMPT_AND_PLACE:
            dst = action.dst_node
            # Evict victims
            for vid in action.victim_instance_ids:
                v_inst = self.cluster_state.instances.get(vid)
                if v_inst:
                    v_inst.state = InstanceState.PAUSED
                    self.cluster_state.release_instance(vid)
                    self.cluster_state.preemptions_log.append({
                        "preemptor_service": sid, "victim_instance": vid,
                        "node_id": dst, "timestamp_s": self.current_time_s
                    })

            # Allocate preemptor (with final capacity lock check to preserve Eq. 4 invariant)
            if self.cluster_state.get_free_vram_mb(dst) < contract.vram_req_mb:
                return
            new_iid = self._next_instance_id(sid, dst)
            self.cluster_state.allocate_instance(new_iid, sid, dst, self.current_time_s, InstanceState.LOADING)
            self.cluster_state.record_action(sid, dst, self.current_time_s)
            warmup_s = max(0.5, self.physics.rng.normal(contract.warmup_time_mean_s, contract.warmup_time_std_s))
            self._schedule_event(self.current_time_s + warmup_s, EventType.INSTANCE_READY, payload=new_iid, priority=4)
            # If PREEMPT_AND_PLACE is replacing an existing overloaded instance, perform MBB handoff
            if action.target_instance_id and action.src_node:
                old_iid = action.target_instance_id
                self.cluster_state.record_action(sid, action.src_node, self.current_time_s)
                self.cluster_state.migrations_log.append({
                    "service_id": sid, "stream_id": action.stream_id,
                    "src": action.src_node, "dst": dst, "timestamp_s": self.current_time_s
                })
                def on_preempt_migration_switch(new_id=new_iid, old_id=old_iid, pause_s=handoff_overhead_s):
                    o_inst = self.cluster_state.instances.get(old_id)
                    n_inst = self.cluster_state.instances.get(new_id)
                    if o_inst:
                        o_inst.state = InstanceState.DRAINING
                    streams = [s for s, i in self.cluster_state.stream_bindings.items() if i == old_id]
                    for s in streams:
                        self.cluster_state.stream_bindings[s] = new_id
                        if n_inst:
                            n_inst.active_stream_bindings.add(s)
                    if n_inst:
                        n_inst.next_available_time_s = max(n_inst.next_available_time_s, self.current_time_s + pause_s)
                    self._schedule_event(self.current_time_s + 0.5, EventType.DRAIN_COMPLETE, payload=old_id, priority=12)
                self._schedule_event(self.current_time_s + warmup_s + 0.001, EventType.CUSTOM_ACTION,
                                    payload=("SWITCH_TRAFFIC", on_preempt_migration_switch), priority=6)

    def _handle_reactive_policy_step(self):
        """Simple baseline: if node GPU util > 85%, migrate one instance to the least utilized node."""
        for nid, telem in self.node_telemetries.items():
            if telem.gpu_util > 0.85:
                # Find candidate instance to migrate
                insts = [self.cluster_state.instances[iid] for iid in self.cluster_state.node_instances.get(nid, [])
                         if self.cluster_state.instances[iid].state == InstanceState.READY]
                if not insts:
                    continue
                cand_inst = insts[0]
                contract = self.service_contracts[cand_inst.service_id]

                # Find least loaded eligible node
                eligible = [n for n in contract.eligible_nodes if n != nid and n in self.node_telemetries]
                if not eligible:
                    continue
                dst_nid = min(eligible, key=lambda n: self.node_telemetries[n].gpu_util)

                # Check VRAM
                if self.cluster_state.get_free_vram_mb(dst_nid) >= contract.vram_req_mb:
                    act = SchedulerAction(
                        action_type=ActionType.MIGRATE,
                        service_id=cand_inst.service_id,
                        src_node=nid,
                        dst_node=dst_nid,
                        target_instance_id=cand_inst.instance_id
                    )
                    self._dispatch_action(act)
                    break
