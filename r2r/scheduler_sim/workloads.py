"""
Exogenous Workload Generator for R2R Benchmarks.

Generates exogenous traces strictly compliant with Section 4.1-4.3:
1. Periodic flows (detection, VLA): deterministic interval r_{k+1} = r_k + P_f
2. Poisson / bursty arrivals for on-demand requests (VLM, Voice)
3. Specialized disturbance injectors for S1-S6:
   - S1: Plug-and-Play new node joining at t=60s
   - S2: High-priority burst of VLA at t=30s under full VRAM utilization
   - S3: Directional wireless corridor fading at t in [40, 80]s with 2s glitches
   - S4: Multi-model co-location interference ablation
   - S5: Tidal pool traffic surge (3x rate at t in [30, 90]s) + affinity streams
   - S6: Cluster scalability sweep (N in {5, 10, 15, 25, 50})
"""

import math
from typing import Dict, List, Optional
import numpy as np
from .models import TaskRequest, ServiceContract


class ExogenousWorkloadGenerator:
    """Generates immutable exogenous arrival traces for paired benchmark comparison."""

    def __init__(self, contracts: Dict[str, ServiceContract], seed: int = 1234):
        self.contracts = contracts
        self.rng = np.random.RandomState(seed)

    def generate_trace_end_to_end_stress(self, duration_s: float = 100.0) -> List[TaskRequest]:
        """
        Comprehensive multi-disturbance stress trace for Table 4 End-to-End Benchmark & Parameter Sweeps.
        Combines all key R2R operating conditions on an N=8 heterogeneous cluster:
        1. Continuous high-rate periodic visual detection (pool) with tidal surge in [25, 65]s
        2. Two concurrent VLA closed-loop control streams (affinity, critical, 80ms deadline),
           with a second arm bursting at t=20s to test preemption / placement under tight VRAM
        3. On-demand VLM physical verification (pool, high priority)
        4. Background voice dialogue session (affinity, low priority)
        """
        requests: List[TaskRequest] = []
        req_id = 0

        # 1. Visual detection (pool, normal) with tidal surge in [25, 65]s
        t = 0.0
        while t < duration_s:
            dt = 0.030 if (25.0 <= t < 65.0) else 0.080
            src = "R3" if (req_id % 2 == 0) else "R4"
            requests.append(TaskRequest(
                request_id=f"e2e_det_{req_id}",
                service_id="vis_detect",
                source_node=src,
                stream_id=None,
                release_time_s=t,
                deadline_s=t + 0.1,
                payload_size_bytes=384 * 1024,
                priority_weight=self.contracts["vis_detect"].weight
            ))
            req_id += 1
            t += dt

        # 2. Continuous VLA arm 1 from R1 (80 ms period)
        t = 0.0
        while t < duration_s:
            requests.append(TaskRequest(
                request_id=f"e2e_vla1_{req_id}",
                service_id="vla_control",
                source_node="R1",
                stream_id="stream_arm_1",
                release_time_s=t,
                deadline_s=t + 0.08,
                payload_size_bytes=512 * 1024,
                priority_weight=self.contracts["vla_control"].weight
            ))
            req_id += 1
            t += 0.08

        # 3. Bursty VLA arm 2 from R2 during t in [20, 80]s
        t = 20.0
        while t < min(80.0, duration_s):
            requests.append(TaskRequest(
                request_id=f"e2e_vla2_{req_id}",
                service_id="vla_control",
                source_node="R2",
                stream_id="stream_arm_2",
                release_time_s=t,
                deadline_s=t + 0.08,
                payload_size_bytes=512 * 1024,
                priority_weight=self.contracts["vla_control"].weight
            ))
            req_id += 1
            t += 0.08

        # 4. VLM physical verification every 2.5s
        t = 1.5
        while t < duration_s:
            requests.append(TaskRequest(
                request_id=f"e2e_vlm_{req_id}",
                service_id="vlm_verify",
                source_node="R1",
                stream_id=None,
                release_time_s=t,
                deadline_s=t + 0.5,
                payload_size_bytes=1024 * 1024,
                priority_weight=self.contracts["vlm_verify"].weight
            ))
            req_id += 1
            t += 2.5

        # 5. Low-priority voice dialogue from R2
        t = 1.0
        while t < duration_s:
            requests.append(TaskRequest(
                request_id=f"e2e_voice_{req_id}",
                service_id="voice_dialogue",
                source_node="R2",
                stream_id="voice_session_1",
                release_time_s=t,
                deadline_s=t + 0.6,
                payload_size_bytes=128 * 1024,
                priority_weight=self.contracts["voice_dialogue"].weight
            ))
            req_id += 1
            t += max(0.5, self.rng.exponential(1.8))

        requests.sort(key=lambda r: r.release_time_s)
        return requests

    def generate_trace_s1_plug_and_play(self, duration_s: float = 120.0) -> List[TaskRequest]:
        """
        S1: Steady high load; new node joins at t=60s.
        Tasks include periodic detection and periodic VLA.
        """
        requests: List[TaskRequest] = []
        req_id = 0

        # Periodic visual detection from R2 (patrol robot)
        dt_det = 0.1  # 100 ms
        t = 0.0
        while t < duration_s:
            requests.append(TaskRequest(
                request_id=f"det_{req_id}",
                service_id="vis_detect",
                source_node="R2",
                stream_id=None,
                release_time_s=t,
                deadline_s=t + 0.1,  # 100 ms deadline
                payload_size_bytes=256 * 1024,  # 256 KB frame
                priority_weight=self.contracts["vis_detect"].weight
            ))
            req_id += 1
            t += dt_det

        # Continuous VLA control stream from R1
        dt_vla = 0.08  # 80 ms
        t = 0.0
        while t < duration_s:
            requests.append(TaskRequest(
                request_id=f"vla_{req_id}",
                service_id="vla_control",
                source_node="R1",
                stream_id="stream_arm_1",
                release_time_s=t,
                deadline_s=t + 0.08,  # 80 ms deadline
                payload_size_bytes=512 * 1024,  # 512 KB image + proprio
                priority_weight=self.contracts["vla_control"].weight
            ))
            req_id += 1
            t += dt_vla

        # Periodic VLM verification requests every 4 seconds
        t = 2.0
        while t < duration_s:
            requests.append(TaskRequest(
                request_id=f"vlm_{req_id}",
                service_id="vlm_verify",
                source_node="R1",
                stream_id=None,
                release_time_s=t,
                deadline_s=t + 0.5,  # 500 ms deadline
                payload_size_bytes=1024 * 1024,  # 1 MB image
                priority_weight=self.contracts["vlm_verify"].weight
            ))
            req_id += 1
            t += 4.0

        requests.sort(key=lambda r: r.release_time_s)
        return requests

    def generate_trace_s2_preemption(self, duration_s: float = 120.0) -> List[TaskRequest]:
        """
        S2: High-priority burst & Preemption.
        Baseline: Cluster is heavily occupied by low-priority voice & redundant detection.
        At t=30s: 2 critical VLA streams burst in concurrently.
        At t=90s: VLA bursts conclude, observing low-priority recovery.
        """
        requests: List[TaskRequest] = []
        req_id = 0

        # 1. Background voice dialogue sessions (R1 and R2)
        # Poisson arrivals of speech turns
        for src, stream in [("R1", "voice_user1"), ("R2", "voice_user2")]:
            t = 1.0
            while t < duration_s:
                # Turn length ~1.5s interval
                requests.append(TaskRequest(
                    request_id=f"voice_{req_id}",
                    service_id="voice_dialogue",
                    source_node=src,
                    stream_id=stream,
                    release_time_s=t,
                    deadline_s=t + 0.6,
                    payload_size_bytes=128 * 1024,
                    priority_weight=self.contracts["voice_dialogue"].weight
                ))
                req_id += 1
                t += max(0.4, self.rng.exponential(1.5))

        # 2. Continuous detection from R2
        t = 0.0
        while t < duration_s:
            requests.append(TaskRequest(
                request_id=f"det_{req_id}",
                service_id="vis_detect",
                source_node="R2",
                stream_id=None,
                release_time_s=t,
                deadline_s=t + 0.1,
                payload_size_bytes=256 * 1024,
                priority_weight=self.contracts["vis_detect"].weight
            ))
            req_id += 1
            t += 0.1

        # 3. Burst VLA 1 & VLA 2 between t=30s and t=90s
        for arm_id, src in [(1, "R1"), (2, "R4")]:
            t = 30.0
            while t < 90.0:
                requests.append(TaskRequest(
                    request_id=f"vla_{arm_id}_{req_id}",
                    service_id="vla_control",
                    source_node=src,
                    stream_id=f"burst_arm_{arm_id}",
                    release_time_s=t,
                    deadline_s=t + 0.08,
                    payload_size_bytes=512 * 1024,
                    priority_weight=self.contracts["vla_control"].weight
                ))
                req_id += 1
                t += 0.08

        requests.sort(key=lambda r: r.release_time_s)
        return requests

    def generate_trace_s3_wireless_degradation(self, duration_s: float = 120.0) -> List[TaskRequest]:
        """
        S3: Directional wireless degradation and seamless Make-Before-Break handoff.
        R2 moves through a corridor between t=40s and t=80s.
        Continuous high-rate visual inspection stream.
        """
        requests: List[TaskRequest] = []
        req_id = 0
        t = 0.0
        while t < duration_s:
            requests.append(TaskRequest(
                request_id=f"det_{req_id}",
                service_id="vis_detect",
                source_node="R2",
                stream_id="patrol_inspection_stream",
                release_time_s=t,
                deadline_s=t + 0.1,
                payload_size_bytes=384 * 1024,  # 384 KB
                priority_weight=self.contracts["vis_detect"].weight
            ))
            req_id += 1
            t += 0.1

        # Periodic VLM verification from R1
        t = 5.0
        while t < duration_s:
            requests.append(TaskRequest(
                request_id=f"vlm_{req_id}",
                service_id="vlm_verify",
                source_node="R1",
                stream_id=None,
                release_time_s=t,
                deadline_s=t + 0.5,
                payload_size_bytes=1024 * 1024,
                priority_weight=self.contracts["vlm_verify"].weight
            ))
            req_id += 1
            t += 6.0

        requests.sort(key=lambda r: r.release_time_s)
        return requests

    def generate_trace_s5_tidal_traffic(self, duration_s: float = 150.0) -> List[TaskRequest]:
        """
        S5: Hybrid affinity + pool elastic scaling under tidal load.
        Pool detection rate triples during t in [30, 90]s, while 2 affinity VLA streams run continuously.
        """
        requests: List[TaskRequest] = []
        req_id = 0

        # Affinity VLA stream 1 & 2
        for arm_id, src in [(1, "R1"), (2, "R4")]:
            t = 0.0
            while t < duration_s:
                requests.append(TaskRequest(
                    request_id=f"vla_{arm_id}_{req_id}",
                    service_id="vla_control",
                    source_node=src,
                    stream_id=f"stream_arm_{arm_id}",
                    release_time_s=t,
                    deadline_s=t + 0.08,
                    payload_size_bytes=512 * 1024,
                    priority_weight=self.contracts["vla_control"].weight
                ))
                req_id += 1
                t += 0.08

        # Tidal pool detection:
        # t in [0, 30): base rate 10 req/s (every 100 ms)
        # t in [30, 90): surge rate 30 req/s (every 33.3 ms)
        # t in [90, 150]: back to 10 req/s
        t = 0.0
        while t < duration_s:
            if 30.0 <= t < 90.0:
                dt = 0.0333  # 30 fps
            else:
                dt = 0.1000  # 10 fps

            requests.append(TaskRequest(
                request_id=f"pool_det_{req_id}",
                service_id="vis_detect",
                source_node="R2",
                stream_id=None,
                release_time_s=t,
                deadline_s=t + 0.1,
                payload_size_bytes=256 * 1024,
                priority_weight=self.contracts["vis_detect"].weight
            ))
            req_id += 1
            t += dt

        requests.sort(key=lambda r: r.release_time_s)
        return requests
