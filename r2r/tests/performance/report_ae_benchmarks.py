#!/usr/bin/env python3
"""Generate CSV metrics, Markdown summary report, and IEEE-style vector figures
from the A+E communication benchmark output directory.

Outputs written to <data_dir>:
  - metrics.csv               : Flat table of all aggregated cases (median, min, max)
  - REPORT.md                 : Structured Markdown report with tables & key ratios
  - figures/comm-ae-panel.{svg,pdf,png} : 3-panel IEEE figure matching Plan Section 6.1:
      (a) A1: 64 KiB – 12 MiB Large-Payload P99 Latency (SHM vs Zenoh vs ROS 2 Fast/Cyclone)
      (b) A2: 1-to-N Fanout (N=1..8, 4 MiB @ 30 Hz) Straggler P99 Latency & Drop/On-Time Rate
      (c) E1: 3-Hop C++ -> Python -> C++ Closed-Loop Stage Breakdown (1 MiB & 4 MiB)
  - figures/comm-ae-periodic.{svg,pdf,png} : Supplementary 2-panel figure for A1 30/60 Hz & E2 periodic deadlines
"""
import argparse
import csv
import json
from pathlib import Path

import matplotlib as mpl
import numpy as np

mpl.use('Agg')
from matplotlib import pyplot as plt
from matplotlib.ticker import FixedLocator, FuncFormatter

# Unified R2R Manuscript Palette (consistent with draw_eval_figures.py)
DARK_BLUE = '#234B77'
BLUE = '#315F9B'
TEAL = '#14796F'
GOLD = '#99651F'
PURPLE = '#7154A0'
ROSE = '#A9445C'
INK = '#22384A'
MUTE = '#496172'
BORDER = '#CAD6E2'

STACK_STYLE = {
    'r2r_shm': ('R2R Graph-SHM', TEAL, '-', 'o'),
    'r2r_zenoh': ('R2R Zenoh', DARK_BLUE, '-', 's'),
    'ros_fastrtps': ('ROS 2 Fast DDS', GOLD, '--', '^'),
    'ros_cyclonedds': ('ROS 2 Cyclone DDS', ROSE, '-.', 'v'),
}


def set_mpl_style():
    mpl.rcParams.update({
        'pdf.fonttype': 42,
        'svg.fonttype': 'none',
        'font.family': 'DejaVu Sans',
        'font.size': 8.2,
        'axes.labelcolor': INK,
        'text.color': INK,
        'xtick.color': INK,
        'ytick.color': INK,
        'axes.spines.top': False,
        'axes.spines.right': False,
        'axes.edgecolor': '#8B9DA6',
        'axes.linewidth': 0.7,
        'xtick.major.size': 2.8,
        'ytick.major.size': 2.8,
        'xtick.labelsize': 7.4,
        'ytick.labelsize': 7.4,
        'axes.titlesize': 8.2,
        'axes.labelsize': 7.8,
        'legend.fontsize': 6.4,
        'axes.axisbelow': True,
    })


def fmt_size(n: int) -> str:
    if n >= (1 << 20):
        return f'{n // (1 << 20)} MiB'
    if n >= 1024:
        return f'{n // 1024} KiB'
    return f'{n} B'


def m_med(case, metric, default=None):
    val = case.get('metrics', {}).get(metric)
    return val['median'] if val is not None else default


def m_rng(case, metric):
    val = case.get('metrics', {}).get(metric)
    if val is None:
        return ''
    return f'[{val["min"]:.2f}, {val["max"]:.2f}]'


def export_csv(summary, out_csv: Path):
    metric_cols = [
        'half_rtt_us_p50', 'half_rtt_us_p95', 'half_rtt_us_p99', 'half_rtt_us_p999', 'throughput_mib_s',
        'one_way_us_p50', 'one_way_us_p95', 'one_way_us_p99', 'one_way_us_p999', 'jitter_us_p99',
        'effective_fps', 'effective_mib_s', 'worst_drop_rate', 'worst_on_time_rate',
        'loop_us_p50', 'loop_us_p95', 'loop_us_p99', 'loop_us_p999',
        'stage_p1_to_p2_us_p50', 'stage_p2_proc_us_p50', 'stage_p2_to_p3_to_p1_us_p50',
        'stage_p1_to_p2_us_mean', 'stage_p2_proc_us_mean', 'stage_p2_to_p3_to_p1_us_mean',
        'loops_per_s', 'upstream_mib_s', 'on_time_rate',
        'aggregate_cpu_core_percent', 'aggregate_rss_mib',
    ]
    fieldnames = ['key', 'experiment', 'stack', 'bytes', 'size_label', 'repeats', 'samples_per_repeat',
                  'rate_hz', 'fanout', 'mode', 'window', 'infer_ms', 'deadline_ms', 'subcase', 'real_op']
    for mc in metric_cols:
        fieldnames.extend([f'{mc}_median', f'{mc}_min', f'{mc}_max'])

    with out_csv.open('w', newline='') as f:
        w = csv.DictWriter(f, fieldnames=fieldnames)
        w.writeheader()
        for key, c in sorted(summary['cases'].items()):
            row = {
                'key': key,
                'experiment': c['experiment'],
                'stack': c['stack'],
                'bytes': c['bytes'],
                'size_label': fmt_size(c['bytes']),
                'repeats': c['repeats'],
                'samples_per_repeat': c['samples_per_repeat'],
            }
            for mk in ('rate_hz', 'fanout', 'mode', 'window', 'infer_ms', 'deadline_ms', 'subcase', 'real_op'):
                row[mk] = c.get('meta', {}).get(mk, '')
            for mc in metric_cols:
                val = c['metrics'].get(mc)
                if val is not None:
                    row[f'{mc}_median'] = f'{val["median"]:.4f}'
                    row[f'{mc}_min'] = f'{val["min"]:.4f}'
                    row[f'{mc}_max'] = f'{val["max"]:.4f}'
            w.writerow(row)


def write_markdown_report(manifest, summary, out_md: Path):
    cases = summary['cases']
    lines = [
        '# R2R vs. ROS 2 Communication Benchmark Report (Plans A1, A2, E1, E2)',
        '',
        f'- **Status**: `{manifest.get("status")}` ({summary["passed_runs"]}/{summary["expected_runs"]} passed)',
        f'- **Host**: `{manifest.get("platform")}` / `{manifest.get("cpu_model")}`',
        f'- **CPU Affinity**: `{manifest.get("cpu_affinity")}`',
        f'- **ROS 2 Distro**: `{manifest.get("ros_distro")}` (Cyclone DDS + Fast DDS)',
        f'- **Aggregation**: {summary["aggregation"]}',
        '',
    ]

    # ---- Table A1-a: Stop-and-Wait Half-RTT ----
    a1_rtt = {k: v for k, v in cases.items() if v['experiment'] == 'A1_rtt'}
    if a1_rtt:
        lines += [
            '## 1. Experiment A1-a: 1-to-1 Large-Payload Stop-and-Wait (Half-RTT)',
            '',
            '| Payload | Stack | P50 (µs) | P95 (µs) | P99 (µs) | P99.9 (µs) | Throughput (MiB/s) | CPU (%) | RSS (MiB) |',
            '|---|---|---:|---:|---:|---:|---:|---:|---:|',
        ]
        for size in sorted({v['bytes'] for v in a1_rtt.values()}):
            for stack in ('r2r_shm', 'r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds'):
                c = a1_rtt.get(f'A1_rtt/{stack}/{size}')
                if not c:
                    continue
                lines.append(
                    f'| {fmt_size(size)} | {STACK_STYLE[stack][0]} '
                    f'| {m_med(c, "half_rtt_us_p50"):,.1f} | {m_med(c, "half_rtt_us_p95"):,.1f} '
                    f'| {m_med(c, "half_rtt_us_p99"):,.1f} | {m_med(c, "half_rtt_us_p999"):,.1f} '
                    f'| {m_med(c, "throughput_mib_s"):,.1f} '
                    f'| {m_med(c, "aggregate_cpu_core_percent"):,.1f} | {m_med(c, "aggregate_rss_mib"):,.1f} |'
                )
        lines.append('')

    # ---- Table A1-b: Periodic 30/60 Hz ----
    a1_per = {k: v for k, v in cases.items() if v['experiment'] == 'A1_periodic'}
    if a1_per:
        lines += [
            '## 2. Experiment A1-b: 1-to-1 Periodic Sensor Stream (30 Hz & 60 Hz)',
            '',
            '| Payload | Rate | Stack | One-Way P50 (µs) | One-Way P99 (µs) | Jitter P99 (µs) | On-Time (%) | Drop (%) | CPU (%) | RSS (MiB) |',
            '|---|---|---|---:|---:|---:|---:|---:|---:|---:|',
        ]
        for rate in sorted({int(v['meta']['rate_hz']) for v in a1_per.values()}):
            for size in sorted({v['bytes'] for v in a1_per.values()}):
                for stack in ('r2r_shm', 'r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds'):
                    c = a1_per.get(f'A1_periodic/{stack}/{size}/{rate}Hz')
                    if not c:
                        continue
                    lines.append(
                        f'| {fmt_size(size)} | {rate} Hz | {STACK_STYLE[stack][0]} '
                        f'| {m_med(c, "one_way_us_p50"):,.1f} | {m_med(c, "one_way_us_p99"):,.1f} '
                        f'| {m_med(c, "jitter_us_p99"):,.1f} '
                        f'| {m_med(c, "worst_on_time_rate")*100:.2f}% | {m_med(c, "worst_drop_rate")*100:.2f}% '
                        f'| {m_med(c, "aggregate_cpu_core_percent"):,.1f} | {m_med(c, "aggregate_rss_mib"):,.1f} |'
                    )
        lines.append('')

    # ---- Table A2: 1-to-N Fanout ----
    a2 = {k: v for k, v in cases.items() if v['experiment'] == 'A2_fanout'}
    if a2:
        lines += [
            '## 3. Experiment A2: 1-to-N Sensor Stream Fanout (30 Hz)',
            '',
            '| Payload | Fanout N | Stack | Straggler P50 (µs) | Straggler P99 (µs) | Straggler Jitter P99 (µs) | Worst On-Time (%) | Worst Drop (%) | Total CPU (%) | Total RSS (MiB) |',
            '|---|---:|---|---:|---:|---:|---:|---:|---:|---:|',
        ]
        for size in sorted({v['bytes'] for v in a2.values()}):
            for n in sorted({v['meta']['fanout'] for v in a2.values()}):
                for stack in ('r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds'):
                    c = a2.get(f'A2_fanout/{stack}/{size}/N{n}/30Hz')
                    if not c:
                        continue
                    lines.append(
                        f'| {fmt_size(size)} | {n} | {STACK_STYLE[stack][0]} '
                        f'| {m_med(c, "one_way_us_p50"):,.1f} | {m_med(c, "one_way_us_p99"):,.1f} '
                        f'| {m_med(c, "jitter_us_p99"):,.1f} '
                        f'| {m_med(c, "worst_on_time_rate")*100:.2f}% | {m_med(c, "worst_drop_rate")*100:.2f}% '
                        f'| {m_med(c, "aggregate_cpu_core_percent"):,.1f} | {m_med(c, "aggregate_rss_mib"):,.1f} |'
                    )
        lines.append('')

    # ---- Table E1: 3-Hop Pure Communication Overhead ----
    e1 = {k: v for k, v in cases.items() if v['experiment'] == 'E1_pipeline'}
    if e1:
        lines += [
            '## 4. Experiment E1: 3-Hop C++ → Python → C++ Closed-Loop Pipeline (T_infer = 0 ms)',
            '',
            '| Payload | Window | Stack | Loop P50 (ms) | Loop P99 (ms) | P1→P2 P50 (ms) | P2 Proc P50 (ms) | P2→P3→P1 P50 (ms) | Throughput (loops/s) | CPU (%) | RSS (MiB) |',
            '|---|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|',
        ]
        for size in sorted({v['bytes'] for v in e1.values()}):
            for w in sorted({v['meta']['window'] for v in e1.values()}):
                for stack in ('r2r_shm', 'r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds'):
                    c = e1.get(f'E1/{stack}/{size}/w{w}')
                    if not c:
                        continue
                    lines.append(
                        f'| {fmt_size(size)} | w={w} | {STACK_STYLE[stack][0]} '
                        f'| {m_med(c, "loop_us_p50")/1000:.3f} | {m_med(c, "loop_us_p99")/1000:.3f} '
                        f'| {m_med(c, "stage_p1_to_p2_us_p50")/1000:.3f} '
                        f'| {m_med(c, "stage_p2_proc_us_p50")/1000:.3f} '
                        f'| {m_med(c, "stage_p2_to_p3_to_p1_us_p50")/1000:.3f} '
                        f'| {m_med(c, "loops_per_s"):,.1f} '
                        f'| {m_med(c, "aggregate_cpu_core_percent"):,.1f} | {m_med(c, "aggregate_rss_mib"):,.1f} |'
                    )
        lines.append('')

    # ---- Table E2: Periodic AI Closed-Loop ----
    e2 = {k: v for k, v in cases.items() if v['experiment'] == 'E2_periodic'}
    if e2:
        lines += [
            '## 5. Experiment E2: Periodic Embodied AI Closed-Loop (30/50 Hz, Simulated & Real NumPy MLP Inference)',
            '',
            '| Workload | Payload | Stack | Loop P50 (ms) | Loop P95 (ms) | Loop P99 (ms) | On-Time (%) | Comm Overhead P50 (ms) | CPU (%) | RSS (MiB) |',
            '|---|---|---|---:|---:|---:|---:|---:|---:|---:|',
        ]
        subcases = sorted({(v['meta']['subcase'], v['bytes']) for v in e2.values()})
        for sub, size in subcases:
            for stack in ('r2r_shm', 'r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds'):
                c = e2.get(f'E2/{stack}/{size}/{sub}')
                if not c:
                    continue
                comm_ms = (m_med(c, 'stage_p1_to_p2_us_p50') + m_med(c, 'stage_p2_to_p3_to_p1_us_p50')) / 1000.0
                lines.append(
                    f'| {sub} | {fmt_size(size)} | {STACK_STYLE[stack][0]} '
                    f'| {m_med(c, "loop_us_p50")/1000:.2f} | {m_med(c, "loop_us_p95")/1000:.2f} '
                    f'| {m_med(c, "loop_us_p99")/1000:.2f} '
                    f'| {m_med(c, "on_time_rate")*100:.2f}% '
                    f'| {comm_ms:.3f} '
                    f'| {m_med(c, "aggregate_cpu_core_percent"):,.1f} | {m_med(c, "aggregate_rss_mib"):,.1f} |'
                )
        lines.append('')

    out_md.write_text('\n'.join(lines) + '\n')


def build_figures(summary, fig_dir: Path):
    fig_dir.mkdir(parents=True, exist_ok=True)
    set_mpl_style()
    cases = summary['cases']

    # --- Main 3-panel IEEE Figure (Section 6.1) ---
    fig, axs = plt.subplots(1, 3, figsize=(7.16, 2.86), gridspec_kw={'width_ratios': [1.02, 1.04, 1.08]})
    fig.subplots_adjust(left=0.075, right=0.985, top=0.68, bottom=0.19, wspace=0.38)
    ax_a, ax_b, ax_c = axs

    # Panel (a): A1 Large-Payload Half-RTT P99 (solid) & P50 (dotted)
    a1_sizes = [65536, 1048576, 4194304, 12582912]
    a1_present = [s for s in a1_sizes if any(f'A1_rtt/{st}/{s}' in cases for st in STACK_STYLE)]
    if a1_present:
        xs = np.arange(len(a1_present))
        for st in ('r2r_shm', 'r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds'):
            lbl, col, ls, mk = STACK_STYLE[st]
            p99_ms, p50_ms, valid_x = [], [], []
            for i, s in enumerate(a1_present):
                c = cases.get(f'A1_rtt/{st}/{s}')
                if c:
                    valid_x.append(i)
                    p50_ms.append(m_med(c, 'half_rtt_us_p50') / 1000.0)
                    p99_ms.append(m_med(c, 'half_rtt_us_p99') / 1000.0)
            if valid_x:
                ax_a.plot(valid_x, p99_ms, linestyle=ls, color=col, marker=mk, ms=3.5, lw=1.35, label=lbl, zorder=4)
                ax_a.plot(valid_x, p50_ms, linestyle=':', color=col, marker=mk, ms=2.2, mfc='white', lw=0.85, alpha=0.8, zorder=3)
        ax_a.set_yscale('log')
        ax_a.set_ylim(2e-3, 2.5e2)
        ax_a.set_xticks(xs, [fmt_size(s) for s in a1_present], fontsize=6.6)
        ax_a.set_ylabel('Half-RTT (ms, log)')
        ax_a.grid(axis='y', color='#E2E8ED', lw=0.6)
        ax_a.set_title('(a) 1-to-1 Payload (P99 solid, P50 dot)', loc='left', pad=30, fontsize=7.2, fontweight='bold')
        ax_a.legend(loc='lower left', bbox_to_anchor=(-0.05, 1.02), ncol=2, frameon=False,
                    handlelength=1.1, columnspacing=0.45, labelspacing=0.22, borderpad=0, fontsize=5.6)

    # Panel (b): A2 1-to-N Fanout (4 MiB @ 30 Hz) Straggler P99 Latency
    target_a2_size = 4194304 if any(f'A2_fanout/{st}/4194304/N1/30Hz' in cases for st in ('r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds')) else 1048576
    fanouts = [1, 2, 4, 8]
    fan_present = [n for n in fanouts if any(f'A2_fanout/{st}/{target_a2_size}/N{n}/30Hz' in cases for st in ('r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds'))]
    if fan_present:
        xf = np.arange(len(fan_present))
        for st in ('r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds'):
            lbl, col, ls, mk = STACK_STYLE[st]
            p99_ms, vx = [], []
            for i, n in enumerate(fan_present):
                c = cases.get(f'A2_fanout/{st}/{target_a2_size}/N{n}/30Hz')
                if c:
                    vx.append(i)
                    p99_ms.append(max(m_med(c, 'one_way_us_p99') / 1000.0, 0.01))
            if vx:
                ax_b.plot(vx, p99_ms, linestyle=ls, color=col, marker=mk, ms=3.8, lw=1.35, label=lbl, zorder=4)
        ax_b.axhline(33.33, color='#7A8B99', ls=':', lw=0.95, label='33.3 ms deadline')
        # Annotate N=8 on-time compliance
        if 8 in fan_present:
            idx8 = fan_present.index(8)
            c_z = cases.get(f'A2_fanout/r2r_zenoh/{target_a2_size}/N8/30Hz')
            c_c = cases.get(f'A2_fanout/ros_cyclonedds/{target_a2_size}/N8/30Hz')
            if c_z:
                y_z = m_med(c_z, 'one_way_us_p99') / 1000.0
                ax_b.annotate('100% on-time', xy=(idx8, y_z), xytext=(idx8 - 0.15, y_z * 0.42),
                              ha='right', fontsize=5.6, fontweight='bold', color=DARK_BLUE,
                              arrowprops=dict(arrowstyle='->', color=DARK_BLUE, lw=0.7, shrinkA=1, shrinkB=2))
            if c_c:
                y_c = m_med(c_c, 'one_way_us_p99') / 1000.0
                ot_c = m_med(c_c, 'worst_on_time_rate') * 100.0
                ax_b.text(idx8 - 0.05, y_c * 1.18, f'{ot_c:.0f}% on-time', ha='right', va='bottom',
                          fontsize=5.5, fontweight='bold', color=ROSE)
        ax_b.set_yscale('log')
        ax_b.set_ylim(3.0, 650.0)
        ax_b.set_xticks(xf, [f'N={n}' for n in fan_present], fontsize=6.8)
        ax_b.set_ylabel('Straggler P99 (ms, log)')
        ax_b.grid(axis='y', color='#E2E8ED', lw=0.6)
        ax_b.set_title(f'(b) 1-to-N Fanout ({fmt_size(target_a2_size)} @ 30 Hz)', loc='left', pad=30, fontsize=7.2, fontweight='bold')
        ax_b.legend(loc='lower left', bbox_to_anchor=(-0.05, 1.02), ncol=2, frameon=False,
                    handlelength=1.1, columnspacing=0.45, labelspacing=0.22, borderpad=0, fontsize=5.6)

    # Panel (c): E1 3-Hop Stage Breakdown (4 MiB, w=1)
    e1_sizes = [s for s in (1048576, 4194304) if any(f'E1/{st}/{s}/w1' in cases for st in STACK_STYLE)]
    if not e1_sizes:
        e1_sizes = [s for s in (65536, 1048576) if any(f'E1/{st}/{s}/w1' in cases for st in STACK_STYLE)]
    if e1_sizes:
        stacks_order = ['r2r_shm', 'r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds']
        short_lbl = {'r2r_shm': 'R2R\nSHM', 'r2r_zenoh': 'R2R\nZenoh', 'ros_fastrtps': 'ROS\nFast', 'ros_cyclonedds': 'ROS\nCyc'}
        target_sz = e1_sizes[-1]
        present_st = [st for st in stacks_order if f'E1/{st}/{target_sz}/w1' in cases]
        xc = np.arange(len(present_st))
        up_vals = [m_med(cases[f'E1/{st}/{target_sz}/w1'], 'stage_p1_to_p2_us_mean') / 1000.0 for st in present_st]
        py_vals = [m_med(cases[f'E1/{st}/{target_sz}/w1'], 'stage_p2_proc_us_mean') / 1000.0 for st in present_st]
        dn_vals = [m_med(cases[f'E1/{st}/{target_sz}/w1'], 'stage_p2_to_p3_to_p1_us_mean') / 1000.0 for st in present_st]
        p99_vals = [m_med(cases[f'E1/{st}/{target_sz}/w1'], 'loop_us_p99') / 1000.0 for st in present_st]

        w = 0.56
        ax_c.bar(xc, up_vals, width=w, color=DARK_BLUE, label='P1→P2 (C++→Py)', zorder=3)
        ax_c.bar(xc, py_vals, width=w, bottom=up_vals, color=TEAL, label='P2 Py view/proc', zorder=3)
        bottom2 = [u + p for u, p in zip(up_vals, py_vals)]
        ax_c.bar(xc, dn_vals, width=w, bottom=bottom2, color=GOLD, label='P2→P3→P1 ack', zorder=3)
        totals = [b + d for b, d in zip(bottom2, dn_vals)]
        for i, (tot, p99) in enumerate(zip(totals, p99_vals)):
            ax_c.text(i, tot + max(totals) * 0.03, f'{tot:.2f}\n(P99:{p99:.1f})', ha='center', va='bottom', fontsize=5.3, color=INK)
        ax_c.set_xticks(xc, [short_lbl[st] for st in present_st], fontsize=6.5)
        ax_c.set_ylabel('Mean Loop Latency (ms)')
        ax_c.set_ylim(0, max(totals) * 1.30 if totals else 1.0)
        ax_c.grid(axis='y', color='#E2E8ED', lw=0.6)
        ax_c.set_title(f'(c) 3-Hop C++→Py→C++ ({fmt_size(target_sz)})', loc='left', pad=30, fontsize=7.2, fontweight='bold')
        ax_c.legend(loc='lower left', bbox_to_anchor=(-0.06, 1.02), ncol=2, frameon=False,
                    handlelength=0.9, columnspacing=0.4, labelspacing=0.22, borderpad=0, fontsize=5.5)

    for ext in ('pdf', 'svg'):
        fig.savefig(fig_dir / f'comm-ae-panel.{ext}')
    fig.savefig(fig_dir / 'comm-ae-panel.png', dpi=240)
    plt.close(fig)

    # --- Supplementary 2-Panel Figure: E2 Periodic AI Closed-Loop Deadline Compliance ---
    e2_workloads = [
        ('30Hz_inf10ms', 4194304, '30 Hz\n10ms (4M)'),
        ('30Hz_inf20ms', 4194304, '30 Hz\n20ms (4M)'),
        ('50Hz_inf10ms', 1048576, '50 Hz\n10ms (1M)'),
        ('50Hz_inf10ms', 4194304, '50 Hz\n10ms (4M)'),
        ('30Hz_realmlp_inf10ms', 4194304, '30 Hz MLP\n10ms (4M)'),
    ]
    e2_avail = [(sub, sz, lbl) for sub, sz, lbl in e2_workloads if f'E2/r2r_shm/{sz}/{sub}' in cases]
    if e2_avail:
        fig2, (ax1, ax2) = plt.subplots(1, 2, figsize=(7.16, 2.86), gridspec_kw={'width_ratios': [1.05, 1.05]})
        fig2.subplots_adjust(left=0.075, right=0.985, top=0.68, bottom=0.22, wspace=0.30)
        xw = np.arange(len(e2_avail))
        bw = 0.19
        stacks = ('r2r_shm', 'r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds')
        for idx, st in enumerate(stacks):
            lbl, col, _, _ = STACK_STYLE[st]
            ot_vals = [m_med(cases[f'E2/{st}/{sz}/{sub}'], 'on_time_rate') * 100.0 for sub, sz, _ in e2_avail]
            p99_vals = [m_med(cases[f'E2/{st}/{sz}/{sub}'], 'loop_us_p99') / 1000.0 for sub, sz, _ in e2_avail]
            pos = xw + (idx - 1.5) * bw
            ax1.bar(pos, ot_vals, width=bw * 0.88, color=col, label=lbl, zorder=3)
            ax2.bar(pos, p99_vals, width=bw * 0.88, color=col, label=lbl, zorder=3)
        ax1.set_ylim(0, 112)
        ax1.set_xticks(xw, [lbl for _, _, lbl in e2_avail], fontsize=6.2)
        ax1.set_ylabel('Closed-Loop On-Time (%)')
        ax1.grid(axis='y', color='#E2E8ED', lw=0.6)
        ax1.set_title('(a) 3-Hop Periodic AI Closed-Loop On-Time Rate', loc='left', pad=30, fontsize=7.6, fontweight='bold')
        ax1.legend(loc='lower left', bbox_to_anchor=(0.0, 1.02), ncol=2, frameon=False, fontsize=5.8, handlelength=1.0, columnspacing=0.6)

        ax2.set_yscale('log')
        ax2.set_ylim(8, 3500)
        ax2.axhline(33.33, color='#7A8B99', ls=':', lw=0.9, label='30 Hz (33.3 ms)')
        ax2.axhline(20.0, color='#A8B8C6', ls='--', lw=0.8, label='50 Hz (20.0 ms)')
        ax2.set_xticks(xw, [lbl for _, _, lbl in e2_avail], fontsize=6.2)
        ax2.set_ylabel('Closed-Loop P99 Latency (ms, log)')
        ax2.grid(axis='y', color='#E2E8ED', lw=0.6)
        ax2.set_title('(b) 3-Hop Periodic AI Closed-Loop P99 Latency', loc='left', pad=30, fontsize=7.6, fontweight='bold')
        ax2.legend(loc='lower left', bbox_to_anchor=(0.0, 1.02), ncol=3, frameon=False, fontsize=5.4, handlelength=1.0, columnspacing=0.5)

        for ext in ('pdf', 'svg'):
            fig2.savefig(fig_dir / f'comm-ae-periodic.{ext}')
        fig2.savefig(fig_dir / 'comm-ae-periodic.png', dpi=240)
        plt.close(fig2)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('data_dir', type=Path)
    args = p.parse_args()

    data_dir = args.data_dir.resolve()
    manifest = json.loads((data_dir / 'manifest.json').read_text())
    summary = json.loads((data_dir / 'summary.json').read_text())

    export_csv(summary, data_dir / 'metrics.csv')
    write_markdown_report(manifest, summary, data_dir / 'REPORT.md')
    build_figures(summary, data_dir / 'figures')
    print(f'Generated {data_dir / "metrics.csv"}, {data_dir / "REPORT.md"}, and {data_dir / "figures/comm-ae-panel.pdf"}')


if __name__ == '__main__':
    main()
