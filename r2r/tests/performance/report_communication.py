#!/usr/bin/env python3
"""Render complete four-language measurements and fixed acceptance decisions."""
import argparse
import csv
import json
from pathlib import Path

import run_cpp_baseline as baseline

LABELS = {
    'r2r-cpp': 'R2R C++', 'r2r-python': 'R2R Python',
    'r2r-cpp-to-python': 'R2R C++→Python', 'r2r-python-to-cpp': 'R2R Python→C++',
    'rmw_cyclonedds_cpp-cpp': 'ROS C++ Cyclone', 'rmw_fastrtps_cpp-cpp': 'ROS C++ Fast DDS',
    'rmw_cyclonedds_cpp-python': 'ROS Python Cyclone', 'rmw_fastrtps_cpp-python': 'ROS Python Fast DDS',
}
MAIN_LABELS = [key for key in LABELS if '-to-' not in key]
METRICS = ('p50_us', 'p95_us', 'p99_us', 'completions_per_s', 'confirmed_payload_mib_s',
           'aggregate_cpu_core_percent', 'aggregate_rss_after_mib')


def load(directory):
    directory = directory.resolve()
    manifest = json.loads((directory / 'manifest.json').read_text())
    if manifest.get('status') != 'passed':
        raise ValueError('Require a successfully completed matrix: '+str(directory))
    result = baseline.summarize(manifest, directory)
    if not result['complete']:
        raise ValueError('Incomplete matrix')
    for key, entry in result['cases'].items():
        if entry['repeats'] != manifest['arguments']['repeats']:
            raise ValueError('Missing repeats: '+key)
    return manifest, result


def metric(summary, label, case, name):
    return summary['cases'][label+'/'+case]['metrics'][name]['median']


def evaluate(summary):
    cases = sorted(key.split('/', 1)[1] for key in summary['cases'] if key.startswith('r2r-cpp/'))
    decisions = []
    for case in cases:
        if case.startswith(('action_feedback/', 'action_cancel/')):
            continue
        for name in ('p50_us', 'p95_us', 'completions_per_s'):
            cpp = metric(summary, 'r2r-cpp', case, name)
            python = metric(summary, 'r2r-python', case, name)
            latency = name.endswith('_us')
            parity_limit = cpp*1.2 + 10 if latency else cpp*.8
            decisions.append(dict(goal='python_cpp_parity', implementation='R2R Python', case=case, metric=name,
                value=python, reference=cpp, limit=parity_limit,
                passed=python <= parity_limit if latency else python >= parity_limit,
                ratio_to_reference=python/cpp))
            for language in ('cpp', 'python'):
                value = metric(summary, 'r2r-'+language, case, name)
                for other, goal, factor in [('python', 'faster_than_ros_python', .5 if latency else 2),
                                             ('cpp', 'close_to_ros_cpp', 1.2 if latency else .8)]:
                    references = {rmw: metric(summary, rmw+'-'+other, case, name)
                                  for rmw in ('rmw_cyclonedds_cpp', 'rmw_fastrtps_cpp')}
                    reference_backend = (min if latency else max)(references, key=references.get)
                    reference = references[reference_backend]
                    limit = reference*factor
                    decisions.append(dict(goal=goal, implementation=LABELS['r2r-'+language], case=case, metric=name,
                        value=value, reference=reference, reference_backend=reference_backend,
                        limit=limit, ratio_to_reference=value/reference,
                        passed=value <= limit if latency else value >= limit))
    groups = {}
    for row in decisions:
        key = row['goal']+'/'+row['implementation']
        groups.setdefault(key, []).append(row)
    return dict(goal_met=all(row['passed'] for row in decisions),
                rules=dict(python_cpp_latency='Python <= C++ * 1.20 + 10 us',
                    python_cpp_rate='Python >= C++ * .80',
                    faster_ros_python='each R2R language: latency <= best rclpy * .50; rate >= best rclpy * 2',
                    close_ros_cpp='each R2R language: latency <= best rclcpp * 1.20; rate >= best rclcpp * .80',
                    included=['topic', 'service', 'action_short'],
                    excluded=['action_feedback: 12ms fixed work', 'action_cancel: 5ms startup fixed work']),
                groups={key:dict(passed=sum(row['passed'] for row in rows), total=len(rows),
                                 goal_met=all(row['passed'] for row in rows)) for key, rows in groups.items()},
                decisions=decisions)


def fmt(value):
    return f'{value:,.2f}'


def write_csv(summary, destination):
    fields = ['implementation', 'case', 'bytes', 'window', 'threads', 'repeats', 'samples_per_repeat']
    fields += [name+'_'+stat for name in METRICS for stat in ('median', 'min', 'max')]
    with destination.open('w', newline='') as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        for key, entry in summary['cases'].items():
            label, case, size, window, threads = key.split('/')
            row = dict(implementation=LABELS.get(label, label), case=case, bytes=int(size), window=int(window[6:]),
                       threads=int(threads[7:]), repeats=entry['repeats'], samples_per_repeat=entry['samples_per_repeat'])
            for name in METRICS:
                for stat, value in entry['metrics'].get(name, {}).items():
                    row[name+'_'+stat] = value
            writer.writerow(row)


def render(primary, sensitivity, out):
    manifest, summary = load(primary)
    if manifest['arguments']['repeats'] < 3:
        raise ValueError('Primary conclusions require at least three repeats')
    decision = evaluate(summary)
    decision['successful_attempt_comparison_goal_met'] = decision['goal_met']
    decision['failed_attempts'] = manifest.get('failed_attempts', [])
    decision['goal_met'] = decision['goal_met'] and not decision['failed_attempts']
    other = load(sensitivity) if sensitivity else None
    out.mkdir(parents=True, exist_ok=True)
    source_root = Path(__file__).resolve().parents[2]
    changed = []
    for relative, digest in manifest['source_sha256'].items():
        path = source_root / relative
        if not path.is_file() or baseline.fingerprint(path) != digest:
            changed.append(relative)
    for absolute, digest in manifest['libraries_sha256'].items():
        if not Path(absolute).is_file() or baseline.fingerprint(absolute) != digest:
            changed.append(absolute)
    if changed:
        raise ValueError('Measured code or binaries changed after measurement: '+str(changed))
    verification = dict(primary=dict(path=str(primary.resolve()), passed_runs=summary['passed_runs'],
                                    expected_runs=summary['expected_runs'], completed_events=summary['completed_events']),
                        source_and_binaries_match=True, goal_met=decision['goal_met'],
                        failed_attempts=len(manifest.get('failed_attempts', [])),
                        resumes=manifest.get('resumes', []),
                        generator_sha256=baseline.fingerprint(Path(__file__)))
    if other:
        verification['sensitivity'] = dict(path=str(sensitivity.resolve()), passed_runs=other[1]['passed_runs'],
            expected_runs=other[1]['expected_runs'], completed_events=other[1]['completed_events'])
    baseline.save(out / 'comparison.json', decision)
    write_csv(summary, out / 'metrics.csv')
    if other:
        baseline.save(out / 'sensitivity-comparison.json', evaluate(other[1]))
    baseline.save(out / 'VERIFICATION.json', verification)
    lines = ['# R2R C++ / Python 与 ROS 2 C++ / Python 通信综合对比', '',
             f'测量日期：{manifest["date"]}；代码：R2R 0.7.5 工作树，HEAD `{manifest["source_head"]}`。', '',
             '**总体验收：'+('通过。' if decision['goal_met'] else '未全部达标。以下逐项列出结果，不能据此宣称两个目标已经实现。')+'**', '',
             '| 目标 | 实现 | 通过指标 / 总指标 | 全部达标 |', '| --- | --- | ---: | --- |']
    for key, row in decision['groups'].items():
        goal, implementation = key.split('/')
        goal = {'python_cpp_parity':'Python/C++ 差距', 'faster_than_ros_python':'至少快于 ROS Python 两倍',
                'close_to_ros_cpp':'接近 ROS C++（20%）'}[goal]
        lines.append(f'| {goal} | {implementation} | {row["passed"]}/{row["total"]} | {"是" if row["goal_met"] else "否"} |')
    lines += ['', '## 测试方法与覆盖', '',
        f'- 主矩阵 {summary["passed_runs"]}/{summary["expected_runs"]} 组通过；{summary["completed_events"]:,} 条业务完成记录，逐条关联序号和 RTT。三轮独立进程、随机顺序，统计各轮统计量的中位数。',
        f'- 主矩阵失败尝试数：{len(manifest.get("failed_attempts", []))}。所有实现统一允许最多 {manifest["arguments"].get("retries", 0)} 次全新进程重试；原始失败命令/日志保存在 manifest.failed_attempts。延迟/吞吐统计来自成功完成的轮次，存在失败时总体验收仍判失败。',
        f'- 断点续测次数：{len(manifest.get("resumes", []))}。已完成轮次保留；恢复前验证载荷代码、SDK、Worker二进制、库、样本数和CPU约束一致。收集器控制逻辑修订及原始manifest快照单独记录。',
        '- rclpy反馈场景先收齐三条反馈再请求终态结果，避免Humble客户端在结果完成时删除反馈回调；计时包含该等待，不增加服务端延时。',
        '- R2R 在真实 Native Worker / Python Worker 内加载原语并执行公开通信 API。启动和管道派发在计时区间外，测量中保留 Worker 的真实运行线程和桥接。ROS 使用独立 rclcpp/rclpy 客户端和服务端。',
        f'- 本矩阵场景：{manifest["arguments"]["cases"]}；载荷：{manifest["arguments"]["sizes"]} B；并发窗口：{manifest["arguments"]["windows"]}。实际语言、RMW 和跨语言覆盖以逐组记录为准。',
        '- Topic载荷为std_msgs/msg/String中的ASCII文本，Service为自定义Echo接口；不代表Image、PointCloud2、二进制Blob等全部消息类型。Service/Action比较的是R2R原语之间的原生互调，未经过ROS进程。',
        '- 计时从构造业务载荷前开始，到收到完整响应并验证全部内容结束。吞吐表示已确认业务完成数/墙钟秒；逻辑 MiB/s 每次回显只计一次载荷。',
        f'- 主矩阵 CPU affinity：`{manifest["cpu_affinity"]}`。机器：{manifest["cpu_model"]}；系统：{manifest["platform"]}；启动器/ROS解释器：{manifest["python"]["version"]}。CPU governor保持原值。',
        '- CPU为实际收发进程消耗之和，可以超过100%；RSS为两进程之和，不能当作独占物理内存或峰值。短测量的CPU统计受系统tick粒度影响。',
        '- 为保留4096条/64MiB账本上限，大Service样本数各实现统一限制：1MiB为每轮19条；P95/P99不代表长期尾延迟。所有样本数和预热数保存在各组result.json。',
        '- 目标只用Topic、Service和短Action评判。反馈和取消有规定的业务等待，单独展示完整RTT和状态验证，避免用固定等待时间掩盖通信开销。',
        '- 差距阈值在正式运行前写入ACCEPTANCE.md；Python/C++延迟容差20%+10µs、吞吐容差20%；相对ROS Python两倍；相对ROS C++延迟20%、吞吐20%。ROS参考按每个指标选择两个RMW中较好值。',
        '', '## 串行 RTT P50（µs）', '',
        '| 场景 | 载荷 | R2R C++ | R2R Python | ROS C++ Cyclone | ROS C++ Fast DDS | ROS Python Cyclone | ROS Python Fast DDS |',
        '| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |']
    for case in ('topic', 'service', 'action_short', 'action_feedback', 'action_cancel'):
        for size in (256,65536,1048576) if case in ('topic','service') else (16,):
            key = f'{case}/{size}/window1/threads1'
            if not all(label+'/'+key in summary['cases'] for label in MAIN_LABELS):
                continue
            lines.append('| '+case+' | '+('业务固定' if case.startswith('action') else str(size))+' | '+
                         ' | '.join(fmt(metric(summary,label,key,'p50_us')) for label in MAIN_LABELS)+' |')
    lines += ['', '## 窗口4的业务完成率（次/秒）', '',
        '| 场景 | 载荷 | R2R C++ | R2R Python | ROS C++ Cyclone | ROS C++ Fast DDS | ROS Python Cyclone | ROS Python Fast DDS |',
        '| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |']
    for case in ('topic','service','action_short'):
        for size in (256,65536,1048576) if case in ('topic','service') else (16,):
            key=f'{case}/{size}/window4/threads1'
            if not all(label+'/'+key in summary['cases'] for label in MAIN_LABELS):
                continue
            lines.append('| '+case+' | '+str(size)+' | '+' | '.join(fmt(metric(summary,label,key,'completions_per_s')) for label in MAIN_LABELS)+' |')
    lines += ['', '## 原生路径与优化', '',
        '1. Python/C++ Service与Action通过相同Worker桥选择同机Unix stream RPC，跨主机与旧宿主保留Zenoh回退；结构化传递和协商MessagePack减少JSON解析与大字符串复制。发现仍使用JSON、保留同名Provider冲突检查。',
        '2. Python Provider短结果等待由业务线程完成时直接回复，有界暂存超时由控制线程处理；删除每次短请求的等待线程池交接，状态和取消继续可响应。',
        '3. Python内存账本直接计算精确JSON字节数和与旧JSON编码一致的SHA-256指纹。SQLite FULL、记录/字节上限和结果不明语义保持；扩展不可用时使用原Python实现。',
        '4. Python Topic接收用持有Zenoh帧或SHM字节所有权的只读缓冲；平面标量类型在Python/C++结构哈希相同时自动共用原生CDR编解码，发送帧直接交给传输层。大字符串接收保留CPython解码器；Python独立注册类型、嵌套/数组、Blob和JSON继续使用通用路径。公开回调仍得到同一消息类。',
        '5. RPC编码与网络等待在同一次GIL释放区间完成，大消息解析和SHA-256允许业务线程继续运行；旧JSON路径保留Python大整数/键转换语义。编码前的转换失败可回退JSON，发送后的错误不重发。',
        '6. 修复Python ROS服务结果误用64KiB控制消息上限，使用4MiB RPC上限；支持1MiB响应并维持结果隔离。',
        '', '## 性能边界与后续方向', '',
        '- 本轮普通Topic仍为Zenoh TCP；任务图端口由编译器选择的SHM不在这一Topic基准中。不能把端口SHM的结果当成自由Topic已经具有自动本机加速。',
        '- 小消息仍受Zenoh收发调度、执行线程唤醒、Python回调/队列和GIL影响。现有跨语言互通复用同一传输不意味着业务回调开销相同。',
        '- Service保留请求去重、状态快照、异步业务执行、结果查询等运行时能力，与ROS Service的直接请求/响应有不同工作量。本轮保留这些能力比较公开API成本。',
        '- 进一步缩小小Topic差距需要支持发现、扇出、多发布者顺序、溢出和重连的自动本机Topic通道。进一步缩小Python Service差距需要将重复的协议/账本操作合并到共享原生实现，同时保持Python业务回调和持久化语义。',
        '- 普通Topic与DDS的完整QoS语义并不等价。本轮没有验证跨主机、ARM64、加密、磁盘持久化、过载或调度恢复下的性能；这些部署条件需要独立测量。',
        '', '## 逐组完整指标', '',
        '每组列出P50/P95/P99、完成率、逻辑载荷吞吐、CPU和RSS；均为三轮统计量中位数。轮间最小/最大值见metrics.csv。', '']
    cases = sorted(key.split('/',1)[1] for key in summary['cases'] if key.startswith('r2r-cpp/'))
    for case in cases:
        lines += ['### '+case, '', '| 实现 | P50 µs | P95 µs | P99 µs | 次/秒 | MiB/s | CPU核% | RSS MiB |',
                  '| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |']
        for label, title in LABELS.items():
            entry=summary['cases'].get(label+'/'+case)
            if not entry:
                continue
            values = [fmt(entry['metrics'][name]['median']) if name in entry['metrics'] else '—' for name in METRICS]
            lines.append('| '+title+' | '+' | '.join(values)+' |')
        lines.append('')
    if other:
        other_manifest, other_summary=other
        lines += ['## 不固定CPU的灵敏度测试', '',
            f'失败尝试数：{len(other_manifest.get("failed_attempts", []))}。',
            f'通过{other_summary["passed_runs"]}/{other_summary["expected_runs"]}组，完成{other_summary["completed_events"]:,}条，CPU affinity `{other_manifest["cpu_affinity"]}`。完整数据保存在独立目录，不与主矩阵混合。', '',
            '| 场景（256B，窗口1） | R2R C++ P50 µs | R2R Python P50 µs | ROS C++较好值 | ROS Python较好值 |',
            '| --- | ---: | ---: | ---: | ---: |']
        for case in ('topic','service'):
            key=f'{case}/256/window1/threads1'
            if not all(label+'/'+key in other_summary['cases'] for label in MAIN_LABELS):
                continue
            best=lambda lang:min(metric(other_summary,rmw+'-'+lang,key,'p50_us') for rmw in ('rmw_cyclonedds_cpp','rmw_fastrtps_cpp'))
            lines.append(f'| {case} | {fmt(metric(other_summary,"r2r-cpp",key,"p50_us"))} | {fmt(metric(other_summary,"r2r-python",key,"p50_us"))} | {fmt(best("cpp"))} | {fmt(best("python"))} |')
    lines += ['', '## 证据文件', '',
        f'- {primary.name}/manifest.json：命令、版本、源码/二进制/库指纹、CPU与载荷环境、退出状态。',
        f'- {primary.name}/*/result.json：逐条序号/RTT、路径说明、预热和实际样本数。',
        f'- {primary.name}/summary.json、metrics.csv：所有场景及轮间范围。',
        '- comparison.json：固定规则、每个指标的参照值、阈值与通过/失败判定，以及失败尝试。',
        '- VERIFICATION.json：矩阵完成与测量源码/二进制校验。', '']
    (out / 'REPORT.md').write_text('\n'.join(lines))
    print(json.dumps(dict(goal_met=decision['goal_met'], groups=decision['groups'], verification=verification), indent=2, ensure_ascii=False))


if __name__ == '__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--primary',type=Path,required=True)
    parser.add_argument('--sensitivity',type=Path)
    parser.add_argument('--out',type=Path,required=True)
    args=parser.parse_args()
    render(args.primary,args.sensitivity,args.out)
