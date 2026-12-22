"""Compare non-debug Python authoring paths with a Git baseline in temp SDK copies."""
import argparse
import json
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PROGRAM = r'''import json, statistics, timeit
import r2r
spec = {'summary':'bench', 'args':[], 'inputs':[], 'outputs':[], 'waits':[], 'emits':[]}
@r2r.primitive(name='R2R.Bench.Function', version='1', author='bench', spec=spec)
def compute(value: int = 1): return {'value':value}
function = UserPrimitive()
@r2r.primitive(name='R2R.Bench.Class', version='1', author='bench', spec=dict(spec,
    request_schema={'type':'object','properties':{'value':{'type':'integer','default':1}}}))
class Compute(r2r.R2RPrimitiveBase):
    def serve(self, request, context): return {'value':request['value']}
primitive = Compute()
@r2r.primitive(name='R2R.Bench.Contracted', version='1', author='bench', spec=dict(spec,
    request_schema={'type':'object','properties':{'value':{'type':'integer','default':1}}}))
def contracted(value: int = 1): return {'value':value}
contracted_function = UserPrimitive()
for _ in range(100):
    function.execute('{}')
    contracted_function.execute('{}')
    primitive.execute_wrapper('{}')
print(json.dumps({label: statistics.median(timeit.repeat(call, number=COUNT, repeat=SAMPLES)) / COUNT * 1e6
    for label, call in [('legacy_function_us', lambda: function.execute('{}')),
                        ('legacy_request_function_us', lambda: contracted_function.execute('{}')),
                        ('class_serve_us', lambda: primitive.execute_wrapper('{}'))]}))
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline', default='308b07e')
    parser.add_argument('--samples', type=int, default=7)
    parser.add_argument('--count', type=int, default=3000)
    parser.add_argument('--cpu', type=int)
    args = parser.parse_args()
    if args.samples < 1 or args.count < 1:
        parser.error('samples and count must be positive')
    if args.cpu is not None:
        os.sched_setaffinity(0, {args.cpu})
    program = PROGRAM.replace('COUNT', str(args.count)).replace('SAMPLES', str(args.samples))
    results = {'before':[], 'after':[]}
    with tempfile.TemporaryDirectory(prefix='r2r-authoring-bench-') as tmp:
        baseline = Path(tmp) / 'baseline'
        shutil.copytree(ROOT / 'python_sdk/r2r', baseline / 'r2r',
                        ignore=shutil.ignore_patterns('__pycache__'))
        tracked = subprocess.check_output(['git', 'ls-tree', '-r', '--name-only', args.baseline, 'python_sdk/r2r'], cwd=ROOT).decode().splitlines()
        for name in tracked:
            relative = Path(name).relative_to('python_sdk/r2r')
            if relative.suffix != '.py':
                continue
            target = baseline / 'r2r' / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(subprocess.check_output(['git', 'show', args.baseline + ':' + name], cwd=ROOT))
        for label, package in [('before',baseline), ('after',ROOT/'python_sdk'),
                               ('after',ROOT/'python_sdk'), ('before',baseline)]:
            process = subprocess.run([sys.executable,'-c',program], capture_output=True,
                text=True, check=True, env=dict(os.environ, PYTHONPATH=str(package)))
            results[label].append(json.loads(process.stdout))
    summary = {}
    for key in results['before'][0]:
        before = statistics.mean(row[key] for row in results['before'])
        after = statistics.mean(row[key] for row in results['after'])
        summary[key] = dict(before_us=before, after_us=after, change_percent=(after/before-1)*100)
    print(json.dumps(dict(baseline=args.baseline, samples=args.samples, count=args.count,
                          cpu=args.cpu, measurements=results, summary=summary), indent=2))


if __name__ == '__main__':
    main()
