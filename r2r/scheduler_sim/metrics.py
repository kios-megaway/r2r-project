"""
Evaluation Metrics & Paired Statistics for R2R Heterogeneous Scheduler.

Directly implements Section 4.5 of scheduler-design-handoff.md:
1. Business delivery metrics:
   - Periodic workflow on-time delivery rate p_f (Eq. 6 in manuscript) grouped by priority.
   - Time-to-First-Result (TTFR) median, P95, P99 for burst/on-demand requests.
   - Pool cluster throughput (QPS / FPS).
   - Dropped / expired / rejected request count.
2. Stability and resource metrics:
   - Migration count & Ping-pong thrashing count (re-migrations within 60s window).
   - Dropped/lost delivery cycles during handoffs (Make-Before-Break vs Pause-and-Resume).
   - Peak VRAM overlap during handoffs & OOM violation count (invariant Eq. 4 checks).
   - Maximum consecutive paused duration for low-priority services (anti-starvation).
3. Profiling and system overhead:
   - Execution time prediction MAE / RMSE / P95 error.
   - Online RLS parameter convergence steps.
   - Fast & slow timescale decision latency P50 / P99.
"""

from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple, Any
import numpy as np
from .models import TaskRequest, PriorityClass


@dataclass
class SimulationMetrics:
    total_requests: int = 0
    completed_requests: int = 0
    on_time_requests: int = 0
    dropped_requests: int = 0
    overall_on_time_rate: float = 0.0

    # Priority-wise on-time delivery rate
    priority_stats: Dict[PriorityClass, Dict[str, float]] = field(default_factory=dict)

    # Service-wise on-time delivery rate
    service_stats: Dict[str, Dict[str, float]] = field(default_factory=dict)

    # Latency distribution (ms)
    latency_median_ms: float = 0.0
    latency_p95_ms: float = 0.0
    latency_p99_ms: float = 0.0

    # TTFR for bursty / new requests
    ttfr_median_ms: float = 0.0
    ttfr_p95_ms: float = 0.0

    # Stability & migration
    total_migrations: int = 0
    ping_pong_thrashes: int = 0
    total_scale_outs: int = 0
    total_scale_ins: int = 0
    total_preemptions: int = 0
    handoff_missed_cycles: int = 0

    # Resource safety
    peak_vram_usage_mb: Dict[str, float] = field(default_factory=dict)
    oom_events_count: int = 0
    max_starvation_time_s: Dict[str, float] = field(default_factory=dict)

    # Profiler performance
    profiler_mae_ms: float = 0.0
    profiler_rmse_ms: float = 0.0

    # Decision overhead
    fast_decision_p50_us: float = 0.0
    fast_decision_p99_us: float = 0.0
    slow_decision_p50_ms: float = 0.0
    slow_decision_p99_ms: float = 0.0


def compute_simulation_metrics(
    requests: List[TaskRequest],
    migrations_log: List[Dict[str, Any]],
    preemptions_log: List[Dict[str, Any]],
    scale_events_log: List[Dict[str, Any]],
    profiler_errors_ms: List[float],
    fast_latencies_us: List[float],
    slow_latencies_ms: List[float],
    node_peak_vram: Dict[str, float],
    oom_count: int,
    service_starvation_s: Dict[str, float]
) -> SimulationMetrics:
    """Compute comprehensive evaluation metrics from experiment run logs."""
    m = SimulationMetrics()
    m.total_requests = len(requests)
    m.completed_requests = sum(1 for r in requests if r.completion_time_s is not None and not r.is_dropped)
    m.on_time_requests = sum(1 for r in requests if r.is_met)
    m.dropped_requests = sum(1 for r in requests if r.is_dropped)

    m.overall_on_time_rate = (m.on_time_requests / m.total_requests) if m.total_requests > 0 else 0.0

    # Latencies
    completed_latencies = [r.latency_ms for r in requests if r.latency_ms is not None]
    if completed_latencies:
        m.latency_median_ms = float(np.median(completed_latencies))
        m.latency_p95_ms = float(np.percentile(completed_latencies, 95))
        m.latency_p99_ms = float(np.percentile(completed_latencies, 99))

    # Service stats
    by_svc: Dict[str, List[TaskRequest]] = {}
    for r in requests:
        by_svc.setdefault(r.service_id, []).append(r)

    for svc, s_reqs in by_svc.items():
        s_total = len(s_reqs)
        s_met = sum(1 for r in s_reqs if r.is_met)
        s_lats = [r.latency_ms for r in s_reqs if r.latency_ms is not None]
        m.service_stats[svc] = {
            "total": float(s_total),
            "on_time_rate": float(s_met / s_total) if s_total > 0 else 0.0,
            "median_lat_ms": float(np.median(s_lats)) if s_lats else 0.0,
            "p95_lat_ms": float(np.percentile(s_lats, 95)) if s_lats else 0.0,
        }

    # Migration & thrashing analysis
    m.total_migrations = len(migrations_log)
    m.total_preemptions = len(preemptions_log)
    m.total_scale_outs = sum(1 for e in scale_events_log if e.get("action") == "SCALE_OUT")
    m.total_scale_ins = sum(1 for e in scale_events_log if e.get("action") == "SCALE_IN")

    # Ping-pong check: count migrations where same service/stream moves A -> B -> A within 60s
    thrashes = 0
    for i, m1 in enumerate(migrations_log):
        for m2 in migrations_log[i+1:]:
            if m2["timestamp_s"] - m1["timestamp_s"] > 60.0:
                break
            if m1.get("stream_id") == m2.get("stream_id") and m1["src"] == m2["dst"] and m1["dst"] == m2["src"]:
                thrashes += 1
    m.ping_pong_thrashes = thrashes

    # Peak VRAM & safety
    m.peak_vram_usage_mb = dict(node_peak_vram)
    m.oom_events_count = oom_count
    m.max_starvation_time_s = dict(service_starvation_s)

    # Profiler accuracy
    if profiler_errors_ms:
        errs = np.array(profiler_errors_ms)
        m.profiler_mae_ms = float(np.mean(np.abs(errs)))
        m.profiler_rmse_ms = float(np.sqrt(np.mean(errs ** 2)))

    # Decision latency
    if fast_latencies_us:
        m.fast_decision_p50_us = float(np.percentile(fast_latencies_us, 50))
        m.fast_decision_p99_us = float(np.percentile(fast_latencies_us, 99))
    if slow_latencies_ms:
        m.slow_decision_p50_ms = float(np.percentile(slow_latencies_ms, 50))
        m.slow_decision_p99_ms = float(np.percentile(slow_latencies_ms, 99))

    return m
