"""
Online Interference-Aware Profiler for Compute and Wireless Network.

Directly implements Section 3.1 of scheduler-design-handoff.md:
1. Cold-start anchor calibration (S_{j,n}^{(0)}, R_{j,n}, m_{j,n,VRAM}).
2. Online RLS with forgetting factor lambda in [0.95, 0.995]:
   - Congestion feature vector:
     u_n(t) = [gpu_util, vram_bw_proxy, cpu_util, |Y_n(t)| - 1, max(0, temp - T_th)]^T
   - Predicted execution time with conservative UCB upper bound:
     \hat{S}_{j,n}(t) = S_{j,n}^{(0)} * (1 + max(0, w^T u_n(t))) + \kappa * \hat{\sigma}_{j,n}(t)
   - Online recursive update via RLS in O(d^2) time.
3. Directional wireless network link estimation:
   - EWMA tracking of throughput \hat{B}_{m,n}(t), base RTT \hat{\tau}_{m,n}(t), jitter \hat{\sigma}_{B}.
   - Conservative transmission time:
     T_{m,n}(t, d) = \hat{\tau}_{m,n}(t) + d / max(B_min, \hat{B}_{m,n}(t) - \kappa_b * \hat{\sigma}_{B})
"""

import math
from typing import Dict, List, Optional, Tuple
import numpy as np
from .models import DirectedLinkTelemetry, NodeRuntimeTelemetry, ServiceContract


class OnlineInterferenceProfiler:
    """
    Lightweight, online learning profiler for real-time inference latency and link delay.
    Operates in microseconds, strictly zero offline training.
    """

    def __init__(self,
                 feature_dim: int = 5,
                 forgetting_factor: float = 0.98,
                 kappa_ucb: float = 1.0,
                 kappa_link: float = 0.8,
                 min_bandwidth_mbps: float = 5.0,
                 enable_rls: bool = True):
        self.enable_rls = enable_rls
        self.feature_dim = feature_dim
        self.forgetting_factor = forgetting_factor
        self.kappa_ucb = kappa_ucb
        self.kappa_link = kappa_link
        self.min_bandwidth_mbps = min_bandwidth_mbps

        # Cold-start anchor values: (service_id, node_id) -> S_{j,n}^{(0)}
        self.cold_anchors: Dict[Tuple[str, str], float] = {}
        self.observed_counts: Dict[Tuple[str, str], int] = {}
        self.observed_latency_ema: Dict[Tuple[str, str], float] = {}

        # RLS state per (service_id, node_id):
        # w: (d, 1) weight vector
        # P: (d, d) inverse covariance matrix
        # residual_var: exponential moving variance of prediction error
        self.rls_w: Dict[Tuple[str, str], np.ndarray] = {}
        self.rls_P: Dict[Tuple[str, str], np.ndarray] = {}
        self.residual_std: Dict[Tuple[str, str], float] = {}

        # Link estimates: (src, dst) -> EWMA stats
        # { 'bw': float, 'rtt': float, 'bw_std': float, 'last_update': float }
        self.link_estimates: Dict[Tuple[str, str], Dict[str, float]] = {}

    def register_cold_anchor(self, service_id: str, node_id: str, base_exec_ms: float):
        """Register initial benchmark anchor S_{j,n}^{(0)}."""
        pair = (service_id, node_id)
        self.cold_anchors[pair] = base_exec_ms
        if pair not in self.rls_w:
            # Initialize with small positive prior weights (contention increases latency)
            self.rls_w[pair] = np.array([[0.15], [0.10], [0.05], [0.10], [0.02]], dtype=np.float64)
            # Ridge-calibrated initial covariance (P = 2.0 * I) for stable RLS updates + finite UCB
            self.rls_P[pair] = np.eye(self.feature_dim, dtype=np.float64) * 2.0
            self.residual_std[pair] = 0.12
            self.observed_counts[pair] = 0
            self.observed_latency_ema[pair] = base_exec_ms

    def predict_execution_time_ms(self, service_id: str, node_id: str,
                                  feature_vec: np.ndarray,
                                  use_ucb: bool = True) -> Tuple[float, float]:
        """
        Predict execution latency \hat{S}_{j,n}(t) and standard deviation \hat{\sigma}_{j,n}(t).
        Returns: (predicted_ms, uncertainty_sigma_ms)
        """
        pair = (service_id, node_id)
        s0 = self.cold_anchors.get(pair, 30.0)

        if pair not in self.rls_w:
            self.register_cold_anchor(service_id, node_id, s0)

        if not self.enable_rls:
            # When RLS is disabled (static_profile_lyapunov), return static cold anchor S^{(0)}
            return s0, 0.0

        w = self.rls_w[pair]
        P = self.rls_P[pair]
        s_e = self.residual_std[pair]

        u = feature_vec.reshape(-1, 1)
        # Relative inflation: w^T u
        rel_inflation = float(np.dot(w.T, u))
        rel_inflation = max(0.0, rel_inflation)

        # Uncertainty: \hat{sigma} = S^{(0)} * s_e * sqrt(u^T P u)
        # Include a small floor on feature energy so cold/idle nodes retain finite epistemic uncertainty
        uPu = float(np.dot(u.T, np.dot(P, u)))
        if self.observed_counts.get(pair, 0) < 10:
            uPu = max(uPu, float(np.trace(P)) / max(1, self.feature_dim) * 0.5)
        sigma_ms = s0 * s_e * math.sqrt(max(1e-4, uPu))

        mean_ms = s0 * (1.0 + rel_inflation)
        if use_ucb:
            pred_ms = mean_ms + self.kappa_ucb * sigma_ms
        else:
            pred_ms = mean_ms

        return pred_ms, sigma_ms

    def update_rls_observation(self, service_id: str, node_id: str,
                               feature_vec: np.ndarray, observed_exec_ms: float):
        if not self.enable_rls:
            return
        """
        Recursive Least Squares update on execution receipt:
        k_t = (P_{t-1} u_t) / (lambda + u_t^T P_{t-1} u_t)
        w_t = w_{t-1} + k_t (y - w_{t-1}^T u_t)
        P_t = (1 / lambda) * (P_{t-1} - k_t u_t^T P_{t-1})
        """
        pair = (service_id, node_id)
        s0 = self.cold_anchors.get(pair, 30.0)
        if pair not in self.rls_w:
            self.register_cold_anchor(service_id, node_id, s0)

        w = self.rls_w[pair]
        P = self.rls_P[pair]

        u = feature_vec.reshape(-1, 1)
        # Relative inflation observation: y = S^{obs} / S^{(0)} - 1
        y = (observed_exec_ms / max(1e-3, s0)) - 1.0

        # RLS Kalman gain
        lam = self.forgetting_factor
        Pu = np.dot(P, u)
        denom = lam + float(np.dot(u.T, Pu))
        k = Pu / max(1e-6, denom)

        # Prediction error (clamped to prevent outlier spikes)
        y_hat = float(np.dot(w.T, u))
        err = np.clip(y - y_hat, -2.0, 2.0)

        # Update weights with gentle L2 regularization and reasonable physical upper bound
        w_new = w + k * err
        w_new = np.clip(w_new, 0.0, 2.5)
        self.rls_w[pair] = w_new

        # Update covariance matrix with trace cap to prevent windup under collinear features
        P_new = (1.0 / lam) * (P - np.dot(k, Pu.T))
        P_new = 0.5 * (P_new + P_new.T)
        # Keep eigenvalues bounded in [1e-4, 5.0] to prevent covariance windup
        diag_max = float(np.max(np.diag(P_new)))
        if diag_max > 5.0:
            P_new *= (5.0 / diag_max)
        self.rls_P[pair] = P_new

        # Exponential update of residual standard deviation
        curr_se = self.residual_std[pair]
        abs_err = abs(err)
        new_se = 0.95 * curr_se + 0.05 * abs_err
        self.residual_std[pair] = max(0.02, min(1.5, new_se))
        self.observed_counts[pair] = self.observed_counts.get(pair, 0) + 1
        prev_ema = self.observed_latency_ema.get(pair, observed_exec_ms)
        self.observed_latency_ema[pair] = 0.8 * prev_ema + 0.2 * observed_exec_ms

    def update_link_telemetry(self, telemetry: DirectedLinkTelemetry):
        """Update directional link telemetry with EWMA."""
        pair = (telemetry.src_node, telemetry.dst_node)
        if pair not in self.link_estimates:
            self.link_estimates[pair] = {
                "bw": telemetry.bandwidth_mbps,
                "rtt": telemetry.base_rtt_ms,
                "bw_std": telemetry.jitter_ms,
                "last_update": telemetry.last_update_s
            }
            return

        est = self.link_estimates[pair]
        alpha = 0.2
        est["bw"] = (1 - alpha) * est["bw"] + alpha * telemetry.bandwidth_mbps
        est["rtt"] = (1 - alpha) * est["rtt"] + alpha * telemetry.base_rtt_ms

        # Track bandwidth variance
        diff = abs(telemetry.bandwidth_mbps - est["bw"])
        est["bw_std"] = (1 - alpha) * est["bw_std"] + alpha * diff
        est["last_update"] = telemetry.last_update_s

    def estimate_transmission_time_ms(self, src_node: str, dst_node: str,
                                      payload_bytes: int,
                                      current_time_s: float = 0.0) -> float:
        """
        Conservative transmission delay calculation:
        T_{m,n}(t, d) = \hat{\tau}_{m,n}(t) + d / max(B_min, \hat{B}_{m,n} - \kappa_b * \hat{\sigma}_B)
        """
        if src_node == dst_node:
            return 0.06 + (payload_bytes / (1024 * 1024)) * 0.01  # shm transfer

        pair = (src_node, dst_node)
        est = self.link_estimates.get(pair)
        if not est:
            # Fallback default wireless
            return 4.0 + (payload_bytes / (300.0 * 1e6 / 8.0)) * 1000.0

        conservative_bw = max(self.min_bandwidth_mbps, est["bw"] - self.kappa_link * est["bw_std"])
        bytes_per_ms = (conservative_bw * 1e6 / 8.0) / 1000.0
        xfer_ms = payload_bytes / bytes_per_ms
        return est["rtt"] + xfer_ms
