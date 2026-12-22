"""Generate an isolated node config; run independently on each device."""
import argparse
import json
from pathlib import Path


def configure(output, *, node_id='seg-owner', ip='127.0.0.1', port=19340, zenoh_port=17464,
              peers=(), owner=True, count=60, backend='mock', model_root='', video='', delay_ms=100):
    if count < 1 or delay_ms < 0:
        raise ValueError('count must be positive and delay_ms nonnegative')
    output = Path(output).resolve()
    if output.exists():
        raise ValueError('choose a new --out directory for each run')
    output.mkdir(parents=True)
    example = Path(__file__).resolve().parent
    result_dir = str(output/'output')
    (output/'output').mkdir()
    names = ['R2R.Example.Segmentation']
    if owner:
        names += ['R2R.Example.FrameSource', 'R2R.Example.ResultSink']
    capabilities = [dict(id=name, implementations=[dict(name='python', driver='python', profiles=[
        dict(name='default', quality=1., costs=dict(latency=.1, energy=.1, compute=.1))])]) for name in names]
    model = dict(backend=backend, model_root=model_root, device='auto', delay_ms=delay_ms, output_dir=result_dir)
    task = dict(id='segmentation_demo', graph_version=2, services=dict(seg=dict(
        primitive='R2R.Example.Segmentation', params=model, scheduling=dict(enabled=True),
        inputs=dict(frames='frames'), outputs=dict(mask='mask', segmented='segmented'))), steps=[
        dict(step_id='source', action='R2R.Example.FrameSource', params=dict(count=count, window=24, video=video, output_dir=result_dir),
             outputs=dict(frames='frames')),
        dict(step_id='sink', action='R2R.Example.ResultSink', params=dict(count=count, output_dir=result_dir), inputs=dict(segmented='segmented')),
        dict(step_id='infer', service='seg', request=dict(count=count), request_timeout_ms=1800000)])
    # Real backends need declared resource budgeting; the mock requests only 1 MiB.
    # Keep model_root paths identical on peers because initialization params are distributed.
    config = dict(node=dict(manifest_path=str(output/'manifest.json'), log_level='info'),
        network=dict(interface_ip=ip, zenoh=dict(mode='peer', connect=list(peers), listen=[ip], listen_port=zenoh_port), visualization=dict(port=port)),
        collaboration=dict(bidding_window_ms=100, silent_threshold=0., safety=dict(min_battery_soc=0.)),
        tasks=dict(config_path=str(output/'tasks.json'), journal_dir=str(output/'journal')),
        extensions=dict(python_primitive_dir=str(example/'primitives'), worker_pool_size=4, worker_pool_min=4, worker_pool_max=4),
        time_sync=dict(enabled=False), daemon=dict(socket_path=str(output/'daemon.sock')), security=dict(local_auth=False))
    manifest = dict(uuid=node_id, morphology=dict(type='Generic'), capabilities=capabilities)
    for name, value in [('node.json', config), ('manifest.json', manifest), ('tasks.json', dict(tasks=[task] if owner else []))]:
        (output/name).write_text(json.dumps(value, indent=2))
    return output/'node.json'

if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', required=True)
    p.add_argument('--node-id', default='seg-owner')
    p.add_argument('--ip', default='127.0.0.1')
    p.add_argument('--port', type=int, default=19340)
    p.add_argument('--zenoh-port', type=int, default=17464)
    p.add_argument('--peer', action='append', default=[])
    p.add_argument('--replica', action='store_true')
    p.add_argument('--count', type=int, default=60)
    p.add_argument('--backend', choices=['mock', 'auto', 'torch', 'openvino'], default='mock')
    p.add_argument('--model-root', default='')
    p.add_argument('--video', default='')
    p.add_argument('--delay-ms', type=int, default=100)
    a = p.parse_args()
    print(configure(a.out, node_id=a.node_id, ip=a.ip, port=a.port, zenoh_port=a.zenoh_port,
        peers=a.peer, owner=not a.replica, count=a.count, backend=a.backend, model_root=a.model_root,
        video=a.video, delay_ms=a.delay_ms))
