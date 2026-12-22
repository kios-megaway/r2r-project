#!/usr/bin/env python3
"""Compare Stream adapters using one compiled C++ read/write plugin.

Run from the R2R source directory:
  /usr/bin/python3 tests/performance/native_stream_benchmark.py --build build-e2e
The timer includes the adapter and mock ports, excluding compilation, model work,
network transport, and distributed frame accounting. It is not an e2e benchmark.
"""
import argparse
import ctypes as C
import json
import platform
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from types import SimpleNamespace

SOURCE = r'''
#include <r2r/primitive.hpp>
class Bench final : public r2r::Primitive {
public:
    r2r::Json execute(r2r::Context& ctx) override {
        const auto count=ctx.param<int>("count",1);
        const auto packed=ctx.param<bool>("packed",false);
        for(int i=0;i<count;++i) {
            auto value=packed ? ctx.read_packed("frames") : ctx.read("frames");
            if(!value)throw std::runtime_error("input missing");
            ctx.write("actions",*value);
        }
        return {{"count",count}};
    }
};
R2R_EXPORT_PRIMITIVE(Bench)
'''


class Reader:
    def __init__(self, value):
        self.value, self.count = value, 0

    def read(self, timeout):
        self.count += 1
        return self.value


class Writer:
    def __init__(self, type_name):
        self.type_name = type_name
        self.count, self.last = 0, None

    def write(self, value):
        self.count += 1
        self.last = value
        return True


def main():
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, default=root/'build-e2e')
    parser.add_argument('--sdk', type=Path, default=root/'python_sdk')
    parser.add_argument('--include', type=Path, default=root/'cpp_sdk/include')
    parser.add_argument('--runs', type=int, default=5)
    parser.add_argument('--shape', choices=('text', 'byte_array', 'packed_bytes', 'all'), default='all')
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    if args.runs < 1:
        parser.error('--runs must be positive')
    build = args.build.resolve()
    sys.path[:0] = [str(args.sdk.resolve()), str(build/'bridge')]
    import r2r_worker_zenoh
    from r2r.native import Host, _plain, load_native_module
    from r2r.msg import message_class
    if not hasattr(r2r_worker_zenoh, '_NativeStreamHost'):
        raise RuntimeError('rebuild the Worker bridge with native Stream support')
    sys.modules['r2r_worker_stream'] = SimpleNamespace(is_cancelled=lambda: False)
    rows = []
    with tempfile.TemporaryDirectory(prefix='r2r-native-stream-bench-') as directory:
        package = Path(directory)
        (package/'lib').mkdir()
        identity = 'R2R.Test.NativeStreamBenchmark'
        spec = dict(id=identity, lang='cpp', version='1.0.0', author='R2R',
                    summary='Stream adapter benchmark', args=[], inputs=[], outputs=[], waits=[], emits=[])
        (package/'r2r_package.yaml').write_text(json.dumps(spec))
        (package/'native-build.json').write_text(json.dumps(dict(sdk_abi=1, id=identity,
            system=platform.system(), architecture=platform.machine())))
        (package/'primitive.cpp').write_text(SOURCE)
        subprocess.run(['c++', '-O2', '-std=c++17', '-pthread', '-shared', '-fPIC',
            '-fvisibility=hidden', '-I'+str(args.include.resolve()), '-I'+str(build/'sdk/include'),
            '-DR2R_PRIMITIVE_ID="'+identity+'"', str(package/'primitive.cpp'),
            '-o', str(package/'lib/primitive.so')], check=True)
        primitive = load_native_module(identity, package).UserPrimitive()
        primitive.init({})
        primitive.configure({})
        primitive.setup()
        optimized = primitive._host
        legacy = optimized._legacy_host
        # The same host without packed-byte negotiation reproduces the previous
        # structured adapter; keep the original host alive for its callbacks.
        arrays = Host.from_buffer_copy(optimized)
        arrays.capabilities &= ~32
        modes = dict(legacy=(legacy, False), structured_arrays=(arrays, False),
                     structured=(optimized, False), packed=(optimized, True))

        def measure(host, packed, payload, count, type_name):
            primitive._host = host
            reader, writer = Reader(payload), Writer(type_name)
            primitive.params = dict(count=count, packed=packed)
            primitive.get_input_stream = lambda name: reader
            primitive.get_output_stream = lambda name: writer
            start = time.perf_counter()
            result = primitive.execute()
            elapsed = time.perf_counter()-start
            assert reader.count == writer.count == result['count'] == count
            # Compare semantic content after timing, including binary/list equivalence.
            assert _plain(writer.last) == _plain(payload)
            assert not primitive._buffers
            return elapsed/count*1e6

        try:
            cases = []
            shapes = ('text', 'byte_array', 'packed_bytes') if args.shape == 'all' else (args.shape,)
            for shape in shapes:
                for size, count in ((64, 1000), (16384, 50), (262144, 5)):
                    cases.append((shape, size, count))
            for shape, size, count in cases:
                if shape == 'text':
                    payload, type_name = dict(json='a'*size), 'r2r_msgs/msg/Json'
                elif shape == 'byte_array':
                    payload, type_name = dict(data=[index % 256 for index in range(size)]), ''
                else:
                    payload = message_class('r2r_msgs/msg/Bytes')(data=bytes(index % 256 for index in range(size)))
                    type_name = 'r2r_msgs/msg/Bytes'
                for host, packed in modes.values():
                    measure(host, packed, payload, 3, type_name)
                samples = {name: [] for name in modes}
                iterations = {name: (max(count, 1000) if name == 'packed' and shape == 'packed_bytes' else count)
                              for name in modes}
                for repeat in range(args.runs):
                    order = list(modes.items())
                    if repeat % 2:
                        order.reverse()
                    for name, (host, packed) in order:
                        samples[name].append(measure(host, packed, payload, iterations[name], type_name))
                medians = {name: statistics.median(values) for name, values in samples.items()}
                rows.append(dict(shape=shape, payload_bytes=size, iterations=iterations,
                    **{name+'_us': value for name, value in medians.items()},
                    packed_speedup_vs_json=medians['legacy']/medians['packed'],
                    packed_speedup_vs_structured_arrays=medians['structured_arrays']/medians['packed'],
                    samples_us=samples))
        finally:
            primitive._host = optimized
            primitive.teardown()
            primitive.cleanup()
    report = dict(machine=platform.machine(), python=platform.python_version(), runs=args.runs,
        scope='in-process C++ read/write with mock ports; excludes model, network and frame ledger',
        modes=dict(legacy='JSON ABI', structured_arrays='structured ABI without packed-byte capability',
                   structured='current structured ABI with read()', packed='current ABI with read_packed()'),
        results=rows)
    text = json.dumps(report, indent=2)
    if args.output:
        args.output.write_text(text+'\n')
    print(text)


if __name__ == '__main__':
    main()
