"""
Standard Simulation Testbed Topologies and Workload Definitions.

Directly implements Section 4.2 of scheduler-design-handoff.md:
- 3 Node classes:
    1. Manipulator robots (e.g. R1, R4): Camera + Arm, mid-low VRAM (8-16 GB), wireless
    2. Patrol edge robots (e.g. R2, R5): Vision sensor, edge VRAM (8 GB), corridor fading
    3. High-VRAM edge compute nodes (e.g. R3, R6): Dedicated GPU (24-48 GB), wired/stable, offload & scaling pool
- 4 Workload classes:
    1. Periodic visual detection (pool, normal priority): P_f = D_f = 100 ms, multi-replica scaling & scale-in
    2. VLM physical verification (pool, high priority): on-demand trigger, large image payload, high VRAM, low P95 TTFR
    3. VLA manipulator closed-loop control (affinity, critical/high): multi-arm concurrent, state affinity, tight slack, preemptor
    4. Voice interaction pipeline (affinity, normal/low): long-horizon dialogue, victim candidate for preemption/pause
"""

from typing import Dict, List, Tuple
from .models import (
    NodeCapacity, ServiceContract, RoutingMode, PriorityClass, HandoffFallback
)


def create_standard_cluster_topology(scale: int = 8) -> Dict[str, NodeCapacity]:
    """
    Construct heterogeneous cluster node topologies for R2R experiments.
    Default scale N=8:
      - 2 Manipulator Robots (R1, R4)
      - 2 Patrol Edge Robots (R2, R5)
      - 4 High-VRAM Edge Compute Nodes (R3, R6, R7, R8)
    Can be dynamically scaled to N=3..50.
    """
    nodes: Dict[str, NodeCapacity] = {}

    if scale < 3:
        raise ValueError("Minimum cluster size is 3 nodes as per specification.")

    # Determine counts based on scale
    # Ratio roughly: 25% manipulators, 25% patrol, 50% compute nodes
    n_manip = max(1, scale // 4)
    n_patrol = max(1, scale // 4)
    n_compute = scale - n_manip - n_patrol

    idx = 1
    # 1. Manipulator Robots (e.g., R1, ...)
    for _ in range(n_manip):
        nid = f"R{idx}"
        nodes[nid] = NodeCapacity(
            node_id=nid,
            node_type="manipulator",
            vram_total_mb=12288.0,        # 12 GB VRAM (RTX 4070 / Jetson Orin AGX 32GB shared)
            ram_total_mb=32768.0,         # 32 GB RAM
            gpu_sm_count=48,
            base_noise_vram_mb=768.0,
            base_noise_ram_mb=2048.0,
            thermal_threshold_c=78.0,
            hardware_tags={"camera", "arm", "cuda", "edge", "wireless"}
        )
        idx += 1

    # 2. Patrol Edge Robots (e.g., R2, ...)
    for _ in range(n_patrol):
        nid = f"R{idx}"
        nodes[nid] = NodeCapacity(
            node_id=nid,
            node_type="patrol",
            vram_total_mb=8192.0,         # 8 GB VRAM (Jetson Orin Nano / RTX 4060)
            ram_total_mb=16384.0,         # 16 GB RAM
            gpu_sm_count=32,
            base_noise_vram_mb=512.0,
            base_noise_ram_mb=1536.0,
            thermal_threshold_c=72.0,
            hardware_tags={"camera", "cuda", "edge", "mobile_wireless"}
        )
        idx += 1

    # 3. High-VRAM Edge Compute Nodes (e.g., R3, ...)
    for _ in range(n_compute):
        nid = f"R{idx}"
        # Vary between 24GB (RTX 4090/3090) and 48GB (RTX 6000 / A6000)
        is_large = (idx % 2 == 0)
        nodes[nid] = NodeCapacity(
            node_id=nid,
            node_type="compute",
            vram_total_mb=49152.0 if is_large else 24576.0,  # 48 GB or 24 GB
            ram_total_mb=65536.0,                            # 64 GB RAM
            gpu_sm_count=128 if is_large else 84,
            base_noise_vram_mb=1024.0,
            base_noise_ram_mb=4096.0,
            thermal_threshold_c=82.0,
            hardware_tags={"cuda", "server_gpu", "wired"}
        )
        idx += 1

    return nodes


def create_standard_service_contracts(all_node_ids: List[str]) -> Dict[str, ServiceContract]:
    """
    Construct the 4 standard heterogeneous AI workflow contracts.
    """
    # Filter node subsets
    manip_nodes = [nid for nid in all_node_ids if nid in {"R1", "R4"}]
    # All nodes with CUDA can host detection/VLM/voice; VLA needs arm hardware or compute offload
    cuda_nodes = all_node_ids

    contracts: Dict[str, ServiceContract] = {}

    # 1. Periodic Visual Detection (pool, normal priority)
    # P_f = D_f = 100 ms, high frame rate, light payload, multi-replica
    contracts["vis_detect"] = ServiceContract(
        service_id="vis_detect",
        name="Periodic Visual Detection",
        routing_mode=RoutingMode.POOL,
        priority_class=PriorityClass.NORMAL,
        preemptible=True,
        stateful_handoff=False,
        handoff_fallback=HandoffFallback.PAUSE_RESUME,
        min_replicas=1,
        max_replicas=4,
        deadline_ms=100.0,
        target_miss_rate=0.02,
        period_ms=100.0,
        vram_req_mb=2560.0,               # ~2.5 GB (e.g. YOLOv8x / RT-DETR)
        ram_req_mb=1024.0,
        warmup_time_mean_s=1.8,
        warmup_time_std_s=0.2,
        base_exec_time_ms=22.0,
        eligible_nodes=list(cuda_nodes)
    )

    # 2. VLM Physical Verification (pool, high priority)
    # On-demand trigger, large image payload + high VRAM, needs low P95 TTFR
    contracts["vlm_verify"] = ServiceContract(
        service_id="vlm_verify",
        name="VLM Physical Acceptance",
        routing_mode=RoutingMode.POOL,
        priority_class=PriorityClass.HIGH,
        preemptible=True,
        stateful_handoff=False,
        handoff_fallback=HandoffFallback.PAUSE_RESUME,
        min_replicas=1,
        max_replicas=2,
        deadline_ms=500.0,
        target_miss_rate=0.05,
        period_ms=None,                   # Event-driven
        vram_req_mb=8192.0,               # ~8 GB (e.g. Qwen2-VL-7B 4-bit / Phi-3-Vision)
        ram_req_mb=4096.0,
        warmup_time_mean_s=4.5,
        warmup_time_std_s=0.5,
        base_exec_time_ms=180.0,
        eligible_nodes=list(cuda_nodes)
    )

    # 3. VLA Manipulator Closed-Loop Control (affinity, critical priority)
    # Multi-arm concurrent, state affinity, tight slack, preemptor
    contracts["vla_control"] = ServiceContract(
        service_id="vla_control",
        name="VLA Manipulator Closed-Loop Control",
        routing_mode=RoutingMode.AFFINITY,
        priority_class=PriorityClass.CRITICAL,
        preemptible=False,                # Critical control loop: non-preemptible
        stateful_handoff=True,            # Stateful handoff hooks export/import_state()
        handoff_fallback=HandoffFallback.NONE, # Make-Before-Break strictly preferred
        min_replicas=1,
        max_replicas=3,
        deadline_ms=80.0,                 # 12.5 Hz closed loop (80 ms)
        target_miss_rate=0.01,            # Max 1% violation
        period_ms=80.0,
        vram_req_mb=9216.0,               # ~9 GB (e.g. OpenVLA / Octo)
        ram_req_mb=4096.0,
        warmup_time_mean_s=5.0,
        warmup_time_std_s=0.6,
        base_exec_time_ms=45.0,
        eligible_nodes=list(cuda_nodes)
    )

    # 4. Voice Interaction Pipeline (affinity, low/normal priority)
    # Long-horizon dialogue context, victim candidate for preemption/pause
    contracts["voice_dialogue"] = ServiceContract(
        service_id="voice_dialogue",
        name="Voice Dialogue ASR/LLM/TTS",
        routing_mode=RoutingMode.AFFINITY,
        priority_class=PriorityClass.LOW,
        preemptible=True,                 # Ideal victim for preemption
        stateful_handoff=True,            # Carries session context
        handoff_fallback=HandoffFallback.PAUSE_RESUME,
        min_replicas=1,
        max_replicas=2,
        deadline_ms=600.0,
        target_miss_rate=0.08,
        period_ms=None,                   # Interactive turns
        vram_req_mb=6144.0,               # ~6 GB (Whisper + Llama-3-8B-Instruct quantized)
        ram_req_mb=3072.0,
        warmup_time_mean_s=3.5,
        warmup_time_std_s=0.4,
        base_exec_time_ms=250.0,
        eligible_nodes=list(cuda_nodes)
    )

    return contracts
