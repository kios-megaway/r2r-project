"""
Fast Timescale Router (ms-level per-request dispatch).

Directly implements Section 3.2 of scheduler-design-handoff.md:
1. 'pool' mode:
   - Evaluates Expected Completion Time (ECT) across all READY instances k in I_j^{ready}(t):
     ECT(k) = max(T_{m, n_k}(t, d), W_k^{queue}(t)) + \hat{S}_{j, n_k}(t)
   - Dispatches to k* = argmin_k ECT(k).
   - If min ECT(k) >= deadline D_j, triggers POOL_OVERLOAD event.
2. 'affinity' mode:
   - Routes stream s strictly to its bound instance k(s).
   - Monitors sliding window deadline slack:
     Slack_s(t) = D_s - (T_{m, n_k}(t, d) + W_k^{queue}(t) + \hat{S}_{j, n_k}(t))
   - If Slack_s(t) < delta_warn consecutively, triggers AFFINITY_DEGRADED event.
"""

from dataclasses import dataclass
from typing import Dict, List, Optional, Tuple, Any
import numpy as np
from .models import RoutingMode, ServiceInstance, TaskRequest, NodeRuntimeTelemetry
from .profiler import OnlineInterferenceProfiler


@dataclass
class RouteDecision:
    target_instance: Optional[ServiceInstance]
    target_node: Optional[str]
    estimated_ect_ms: float
    trigger_slow_event: Optional[str] = None  # e.g., 'POOL_OVERLOAD', 'AFFINITY_DEGRADED'
    details: Optional[Dict[str, Any]] = None


class FastTimescaleRouter:
    """
    Sub-millisecond per-request dispatcher.
    Stateless with respect to cluster topology; relies on READY instances.
    """

    def __init__(self,
                 slack_warning_threshold_ms: float = 15.0,
                 consecutive_warning_limit: int = 3):
        self.slack_warning_threshold_ms = slack_warning_threshold_ms
        self.consecutive_warning_limit = consecutive_warning_limit

        # Stream degradation counters: stream_id -> count
        self.stream_warning_counts: Dict[str, int] = {}

    def route_request(self,
                      request: TaskRequest,
                      ready_instances: List[ServiceInstance],
                      stream_bindings: Dict[str, str],
                      profiler: OnlineInterferenceProfiler,
                      node_telemetries: Dict[str, NodeRuntimeTelemetry],
                      current_time_s: float) -> RouteDecision:
        """Execute instantaneous routing decision in microseconds."""
        if not ready_instances:
            # No ready instance available
            return RouteDecision(
                target_instance=None,
                target_node=None,
                estimated_ect_ms=999999.0,
                trigger_slow_event="NO_READY_INSTANCE"
            )

        # 1. Affinity Mode Routing
        if request.stream_id is not None:
            bound_inst_id = stream_bindings.get(request.stream_id)
            target_inst = next((inst for inst in ready_instances if inst.instance_id == bound_inst_id), None)

            if target_inst is not None:
                # Bound instance exists and is READY
                node_id = target_inst.node_id
                node_telem = node_telemetries.get(node_id)
                f_vec = node_telem.feature_vector() if node_telem else np.zeros(5)

                # Estimate execution (with UCB upper bound) and transmission
                pred_s_ms, _ = profiler.predict_execution_time_ms(request.service_id, node_id, f_vec, use_ucb=True)
                xfer_ms = profiler.estimate_transmission_time_ms(request.source_node, node_id, request.payload_size_bytes, current_time_s)
                queue_wait_ms = target_inst.estimated_queue_workload_ms

                ect_ms = max(xfer_ms, queue_wait_ms) + pred_s_ms
                slack_ms = (request.deadline_s - request.release_time_s) * 1000.0 - ect_ms

                # Monitor slack degradation
                slow_event = None
                if slack_ms < self.slack_warning_threshold_ms:
                    cnt = self.stream_warning_counts.get(request.stream_id, 0) + 1
                    self.stream_warning_counts[request.stream_id] = cnt
                    if cnt >= self.consecutive_warning_limit:
                        slow_event = f"AFFINITY_DEGRADED:{request.stream_id}"
                else:
                    self.stream_warning_counts[request.stream_id] = 0

                return RouteDecision(
                    target_instance=target_inst,
                    target_node=node_id,
                    estimated_ect_ms=ect_ms,
                    trigger_slow_event=slow_event,
                    details={"mode": "affinity", "slack_ms": slack_ms}
                )
            else:
                # First request of stream or bound instance missing: route to best candidate and bind
                pass

        # 2. Pool Mode Routing (or unbound initial stream request)
        best_inst: Optional[ServiceInstance] = None
        min_ect_ms = 999999.0

        for inst in ready_instances:
            node_id = inst.node_id
            node_telem = node_telemetries.get(node_id)
            f_vec = node_telem.feature_vector() if node_telem else np.zeros(5)

            pred_s_ms, _ = profiler.predict_execution_time_ms(request.service_id, node_id, f_vec, use_ucb=True)
            xfer_ms = profiler.estimate_transmission_time_ms(request.source_node, node_id, request.payload_size_bytes, current_time_s)
            queue_wait_ms = inst.estimated_queue_workload_ms

            # ECT(k) = max(T_{m, n_k}(t, d), W_k^{queue}(t)) + \hat{S}_{j, n_k}(t)
            ect_ms = max(xfer_ms, queue_wait_ms) + pred_s_ms

            if ect_ms < min_ect_ms:
                min_ect_ms = ect_ms
                best_inst = inst

        req_deadline_budget_ms = (request.deadline_s - request.release_time_s) * 1000.0
        slow_event = None
        if min_ect_ms >= req_deadline_budget_ms:
            slow_event = f"POOL_OVERLOAD:{request.service_id}"

        return RouteDecision(
            target_instance=best_inst,
            target_node=best_inst.node_id if best_inst else None,
            estimated_ect_ms=min_ect_ms,
            trigger_slow_event=slow_event,
            details={"mode": "pool"}
        )
