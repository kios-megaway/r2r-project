"""
Automated Experiment Suite for S1-S6 Verification and Baseline Ablation.

Directly implements Section 4.3 and 4.4 of scheduler-design-handoff.md:
- S1: Plug-and-Play new node joining at t=60s
- S2: High-priority burst & Preemption
- S3: Directional wireless corridor fading & Make-Before-Break migration
- S4: Multi-model co-location interference & Online Profiler RLS ablation
- S5: Hybrid affinity + pool elastic scaling under tidal load
- S6: Cluster scalability sweep (N in {5, 10, 15, 25, 50})
"""

import copy
import os
import sys
import time
from typing import Dict, List, Tuple
import numpy as np

from .models import NodeCapacity, ServiceContract, TaskRequest, PriorityClass
from .topologies import create_standard_cluster_topology, create_standard_service_contracts
from .workloads import ExogenousWorkloadGenerator
from .runner import SimulationRunner
from .metrics import SimulationMetrics


def clone_requests(requests: List[TaskRequest]) -> List[TaskRequest]:
    return [TaskRequest(
        request_id=r.request_id,
        service_id=r.service_id,
        source_node=r.source_node,
        stream_id=r.stream_id,
        release_time_s=r.release_time_s,
        deadline_s=r.deadline_s,
        payload_size_bytes=r.payload_size_bytes,
        priority_weight=r.priority_weight
    ) for r in requests]


def run_experiment_s1_plug_and_play() -> Dict[str, SimulationMetrics]:
    """
    S1: Plug-and-Play Verification.
    At t=60s, a new high-performance compute node R9 joins dynamically.
    Evaluates zero-training cold-start adaptation and latency drop.
    """
    print("\n" + "="*70)
    print(" Running Experiment S1: New Node Plug-and-Play (t=60s Node Join)")
    print("="*70)

    topo = create_standard_cluster_topology(8)
    contracts = create_standard_service_contracts(list(topo.keys()))
    gen = ExogenousWorkloadGenerator(contracts, seed=101)
    trace = gen.generate_trace_s1_plug_and_play(duration_s=100.0)

    init_placements = {
        'vis_detect': ['R2', 'R5'],
        'vla_control': ['R1'],
        'vlm_verify': ['R5']
    }

    # New node R9 specs
    new_node_r9 = NodeCapacity(
        node_id="R9",
        node_type="compute",
        vram_total_mb=49152.0,
        ram_total_mb=65536.0,
        gpu_sm_count=128,
        base_noise_vram_mb=1024.0,
        hardware_tags={"cuda", "server_gpu", "wired"}
    )
    for c in contracts.values():
        c.eligible_nodes.append("R9")

    results: Dict[str, SimulationMetrics] = {}
    policies = ["static_placement", "reactive_telemetry", "r2r_lyapunov"]

    for pol in policies:
        reqs = clone_requests(trace)
        runner = SimulationRunner(topo, contracts, policy_name=pol, policy_params={'V': 0.5, 'kappa_ucb': 0.3}, seed=101)
        runner.setup_initial_instances(init_placements)

        # Schedule R9 node join event at t=60.0s
        from .engine import EventType
        runner._schedule_event(60.0, EventType.CUSTOM_ACTION, payload=("NODE_JOIN", new_node_r9), priority=1)

        metrics = runner.run(reqs, end_time_s=105.0)
        results[pol] = metrics
        print(f"[{pol:20s}] On-Time: {metrics.overall_on_time_rate*100:5.1f}% | Median: {metrics.latency_median_ms:5.1f}ms | Migrations: {metrics.total_migrations}")

    return results


def run_experiment_s2_preemption() -> Dict[str, SimulationMetrics]:
    """
    S2: High-Priority Burst & Priority Preemption.
    At t=30s, 2 concurrent VLA streams burst into a VRAM-saturated cluster.
    Compares No-Preemption vs Full R2R Preemption and Anti-Starvation recovery.
    """
    print("\n" + "="*70)
    print(" Running Experiment S2: High-Priority Burst & Preemption (t=30s VLA Burst)")
    print("="*70)

    # Constrained topology: 4 nodes (saturate VRAM across R1, R2, R3, R4 so VLA burst must preempt)
    topo = create_standard_cluster_topology(4)
    # Constrain R3/R4 VRAM in S2 to realistic edge-cluster saturation (>90% VRAM occupied)
    topo["R3"].vram_total_mb = 16384.0
    topo["R4"].vram_total_mb = 16384.0
    contracts = create_standard_service_contracts(list(topo.keys()))
    gen = ExogenousWorkloadGenerator(contracts, seed=202)
    trace = gen.generate_trace_s2_preemption(duration_s=100.0)

    # Saturate VRAM (>90%) with voice, VLM, and detection so VLA (9216 MB) cannot fit without preemption
    init_placements = {
        'vis_detect': ['R1', 'R2', 'R3'],
        'voice_dialogue': ['R1', 'R4'],
        'vlm_verify': ['R3', 'R4']
    }

    results: Dict[str, SimulationMetrics] = {}
    policies = ["no_preemption", "r2r_lyapunov"]

    for pol in policies:
        reqs = clone_requests(trace)
        runner = SimulationRunner(topo, contracts, policy_name=pol, policy_params={'V': 0.5, 'kappa_ucb': 0.3}, seed=202)
        runner.setup_initial_instances(init_placements)
        metrics = runner.run(reqs, end_time_s=105.0)
        results[pol] = metrics

        vla_stat = metrics.service_stats.get("vla_control", {})
        voice_stat = metrics.service_stats.get("voice_dialogue", {})
        print(f"[{pol:20s}] Overall On-Time: {metrics.overall_on_time_rate*100:5.1f}% | Preemptions: {metrics.total_preemptions}")
        print(f"  -> VLA (Critical) On-Time: {vla_stat.get('on_time_rate', 0)*100:5.1f}% | Median: {vla_stat.get('median_lat_ms', 0):5.1f}ms")
        print(f"  -> Voice (Low)    On-Time: {voice_stat.get('on_time_rate', 0)*100:5.1f}% | Median: {voice_stat.get('median_lat_ms', 0):5.1f}ms")

    return results


def run_experiment_s3_wireless_handoff() -> Dict[str, SimulationMetrics]:
    """
    S3: Directional Wireless Corridor Fading & Make-Before-Break Handoff.
    R2 moves through weak wireless corridor at t in [40, 80]s.
    Compares Zero-Penalty (excessive thrashing) vs R2R Lyapunov (hysteresis & smooth handoff).
    """
    print("\n" + "="*70)
    print(" Running Experiment S3: Wireless Corridor Fading & Anti-Thrashing Handoff")
    print("="*70)

    topo = create_standard_cluster_topology(6)
    contracts = create_standard_service_contracts(list(topo.keys()))
    gen = ExogenousWorkloadGenerator(contracts, seed=303)
    trace = gen.generate_trace_s3_wireless_degradation(duration_s=100.0)

    init_placements = {
        'vis_detect': ['R3', 'R5'],
        'vlm_verify': ['R5']
    }

    results: Dict[str, SimulationMetrics] = {}
    policies = ["zero_penalty_greedy", "r2r_lyapunov"]

    for pol in policies:
        reqs = clone_requests(trace)
        runner = SimulationRunner(topo, contracts, policy_name=pol, policy_params={'V': 0.5, 'kappa_ucb': 0.3, 'dwell_s': 15.0}, seed=303)
        runner.setup_initial_instances(init_placements)

        # Inject corridor fading on R3 (initial vis_detect host) & R5 at t in [40, 80]s:
        # 80% bandwidth drop, 4x RTT, periodic 2s glitch spikes
        runner.physics.add_channel_disturbance(
            node_id="R3",
            start_s=40.0,
            end_s=80.0,
            bandwidth_factor=0.20,
            rtt_multiplier=4.0,
            spike_noise=True
        )
        runner.physics.add_channel_disturbance(
            node_id="R5",
            start_s=40.0,
            end_s=80.0,
            bandwidth_factor=0.30,
            rtt_multiplier=3.0,
            spike_noise=True
        )

        metrics = runner.run(reqs, end_time_s=105.0)
        results[pol] = metrics
        print(f"[{pol:20s}] On-Time: {metrics.overall_on_time_rate*100:5.1f}% | Migrations: {metrics.total_migrations} | Thrashes: {metrics.ping_pong_thrashes}")

    return results


def run_experiment_s4_profiler_ablation() -> Dict[str, SimulationMetrics]:
    """
    S4: Concurrent Interference & Online Profiler Ablation.
    Compares Static Cold Benchmark vs Online RLS + UCB Profiler under high multi-model load.
    """
    print("\n" + "="*70)
    print(" Running Experiment S4: Concurrent Interference & Online Profiler Ablation")
    print("="*70)

    topo = create_standard_cluster_topology(6)
    contracts = create_standard_service_contracts(list(topo.keys()))
    gen = ExogenousWorkloadGenerator(contracts, seed=404)
    trace = gen.generate_trace_s1_plug_and_play(duration_s=80.0)

    # Dense co-location on high-VRAM compute nodes (R3, R4) to induce real multi-task SM/VRAM interference without OOM
    init_placements = {
        'vis_detect': ['R2', 'R3'],
        'vla_control': ['R3'],
        'vlm_verify': ['R3'],
        'voice_dialogue': ['R1']
    }

    results: Dict[str, SimulationMetrics] = {}
    policies = ["static_profile_lyapunov", "r2r_lyapunov"]

    for pol in policies:
        reqs = clone_requests(trace)
        runner = SimulationRunner(topo, contracts, policy_name=pol, policy_params={'V': 0.5, 'kappa_ucb': 0.3}, seed=404)
        runner.setup_initial_instances(init_placements)
        metrics = runner.run(reqs, end_time_s=85.0)
        results[pol] = metrics
        print(f"[{pol:25s}] On-Time: {metrics.overall_on_time_rate*100:5.1f}% | Latency P95: {metrics.latency_p95_ms:5.1f}ms | Profiler MAE: {metrics.profiler_mae_ms:5.2f}ms")

    return results


def run_experiment_s5_tidal_scaling() -> Dict[str, SimulationMetrics]:
    """
    S5: Hybrid Affinity + Pool Elastic Scaling under Tidal Traffic.
    Pool traffic triples during t in [30, 90]s, while affinity streams run concurrently.
    Verifies automatic SCALE_OUT and cooldown SCALE_IN.
    """
    print("\n" + "="*70)
    print(" Running Experiment S5: Hybrid Affinity + Pool Elastic Scaling (Tidal Surge)")
    print("="*70)

    topo = create_standard_cluster_topology(8)
    contracts = create_standard_service_contracts(list(topo.keys()))
    gen = ExogenousWorkloadGenerator(contracts, seed=505)
    trace = gen.generate_trace_s5_tidal_traffic(duration_s=120.0)

    init_placements = {
        'vis_detect': ['R3'],
        'vla_control': ['R1', 'R2']
    }

    results: Dict[str, SimulationMetrics] = {}
    policies = ["static_placement", "r2r_lyapunov"]

    for pol in policies:
        reqs = clone_requests(trace)
        runner = SimulationRunner(topo, contracts, policy_name=pol, policy_params={'V': 0.5, 'kappa_ucb': 0.3, 'cooldown_s': 15.0}, seed=505)
        runner.setup_initial_instances(init_placements)
        metrics = runner.run(reqs, end_time_s=125.0)
        results[pol] = metrics
        print(f"[{pol:20s}] On-Time: {metrics.overall_on_time_rate*100:5.1f}% | Scale-Outs: {metrics.total_scale_outs} | Scale-Ins: {metrics.total_scale_ins}")

    return results


def run_experiment_s6_scalability() -> Dict[int, Dict[str, float]]:
    """
    S6: Cluster Scale Sweep (N in {5, 10, 15, 25, 50}).
    Measures decision latency P50 and P99 for slow timescale Lyapunov optimizer.
    """
    print("\n" + "="*70)
    print(" Running Experiment S6: Scalability Sweep (N in {5, 10, 15, 25, 50})")
    print("="*70)

    scales = [5, 10, 15, 25, 50]
    latencies: Dict[int, Dict[str, float]] = {}

    for n in scales:
        topo = create_standard_cluster_topology(n)
        contracts = create_standard_service_contracts(list(topo.keys()))
        gen = ExogenousWorkloadGenerator(contracts, seed=606)
        trace = gen.generate_trace_s1_plug_and_play(duration_s=25.0)

        init_placements = {
            'vis_detect': ['R2', 'R3'],
            'vla_control': ['R1'],
            'vlm_verify': ['R3']
        }

        runner = SimulationRunner(topo, contracts, policy_name="r2r_lyapunov", policy_params={'V': 0.5, 'kappa_ucb': 0.3}, seed=606)
        runner.setup_initial_instances(init_placements)
        metrics = runner.run(trace, end_time_s=30.0)

        latencies[n] = {
            "fast_p50_us": metrics.fast_decision_p50_us,
            "fast_p99_us": metrics.fast_decision_p99_us,
            "slow_p50_ms": metrics.slow_decision_p50_ms,
            "slow_p99_ms": metrics.slow_decision_p99_ms,
        }
        print(f"Scale N={n:2d} nodes -> Slow P50: {metrics.slow_decision_p50_ms:.3f} ms, P99: {metrics.slow_decision_p99_ms:.3f} ms | Fast P50: {metrics.fast_decision_p50_us:.2f} us")

    return latencies


def run_full_evaluation_suite():
    """Run all 6 standard benchmark experiments."""
    start_all = time.time()
    print("######################################################################")
    print("       R2R HETEROGENEOUS CLUSTER SCHEDULER SIMULATION SUITE          ")
    print("######################################################################")

    r1 = run_experiment_s1_plug_and_play()
    r2 = run_experiment_s2_preemption()
    r3 = run_experiment_s3_wireless_handoff()
    r4 = run_experiment_s4_profiler_ablation()
    r5 = run_experiment_s5_tidal_scaling()
    r6 = run_experiment_s6_scalability()

    elapsed = time.time() - start_all
    print("\n" + "#"*70)
    print(f" All 6 Scenarios Successfully Completed in {elapsed:.2f} s")
    print("#"*70)


if __name__ == "__main__":
    run_full_evaluation_suite()
