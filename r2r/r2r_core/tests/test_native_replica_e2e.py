"""Run the existing replica acceptance scenarios with compiled C++ handlers."""
import ast
import atexit
import hashlib
import shutil
import tempfile
import json
import os
from pathlib import Path
import platform
import subprocess
import unittest

from test_replica_e2e import ReplicaE2E as _ReplicaE2E
from test_step_management_e2e import BUILD

ROOT = Path(__file__).resolve().parents[2]
_CACHE = tempfile.TemporaryDirectory(prefix='r2r-native-fixtures-')
atexit.register(_CACHE.cleanup)

REQUEST_SOURCE = r'''
#include <r2r/primitive.hpp>
#include <chrono>
#include <cstdlib>
#include <map>
#include <thread>
#include <unistd.h>
class Handler final : public r2r::Primitive {
    std::map<std::string,int> counts;
    static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
public:
    void setup() override { counts.clear(); }
    r2r::Result serve(const r2r::Json& request, r2r::InvocationContext& ctx) override {
        const auto key=ctx.affinity_key.empty()?ctx.service_id:ctx.affinity_key;
        if(request.value("increment",true))++counts[key];
        const double started=now();
        std::this_thread::sleep_for(std::chrono::duration<double>(request.value("delay",.1)));
        int total=0;for(const auto& item:counts)total+=item.second;
        return {{"pid",getpid()},{"started",started},{"ended",now()},{"count",counts[key]},
                {"total",total},{"affinity_key",ctx.affinity_key},{"executor",std::getenv("R2R_NODE_UUID")}};
    }
    r2r::Json export_state(const r2r::StateContext& ctx) override {
        if(!ctx.affinity_key.empty())return {{"count",counts[ctx.affinity_key]}};
        return {{"counts",counts}};
    }
    void import_state(const r2r::Json& state,const r2r::StateContext& ctx) override {
        if(!ctx.affinity_key.empty())counts[ctx.affinity_key]=state.at("count");
        else counts=state.at("counts").get<std::map<std::string,int>>();
    }
    r2r::Json export_delta(const r2r::StateContext& ctx) override { return {{"counts",{{ctx.replica_id,counts[ctx.replica_id]}}}}; }
    void merge_state(const r2r::Json& delta,const r2r::StateContext&) override {
        for(const auto& item:delta.at("counts").items())counts[item.key()]=std::max(counts[item.key()],item.value().get<int>());
    }
};
R2R_EXPORT_PRIMITIVE(Handler)
'''
STREAM_SOURCE = r'''
#include <r2r/primitive.hpp>
#include <chrono>
#include <thread>
#include <unistd.h>
class Handler final : public r2r::Primitive {
public:
    r2r::Result serve(const r2r::Json&, r2r::InvocationContext& ctx) override { return ctx.result(); }
    r2r::Json execute(r2r::Context& ctx) override {
        while(!ctx.cancelled()) {
            auto frame=ctx.read("frames",100);
            if(!frame)continue;
            auto value=r2r::Json::parse(frame->at("json").get<std::string>());
            std::this_thread::sleep_for(std::chrono::milliseconds(80+value.at("sample_id").get<int>()%3*10));
            value["pid"]=getpid();
            ctx.write("actions",{{"json",value.dump()}});
        }
        return r2r::Json::object();
    }
};
R2R_EXPORT_PRIMITIVE(Handler)
'''


SERVE_STREAM_SOURCE = r'''
#include <r2r/primitive.hpp>
#include <chrono>
#include <thread>
#include <unistd.h>
class Handler final : public r2r::Primitive {
public:
    r2r::Result serve(const r2r::Json&,r2r::InvocationContext& ctx) override {
        auto frame=ctx.read("frames",10000);
        if(!frame)throw std::runtime_error("Stream input did not arrive");
        auto value=r2r::Json::parse(frame->at("json").get<std::string>());
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        value["pid"]=getpid();
        ctx.write("actions",{{"json",value.dump()}});
        return ctx.result({{"request_id",ctx.request_id},{"sample_id",value.at("sample_id")}});
    }
};
R2R_EXPORT_PRIMITIVE(Handler)
'''


def compile_package(root, name, spec, source):
    target = root / name.replace('.', '_')
    (target / 'lib').mkdir(parents=True)
    spec = dict(spec, id=name, lang='cpp', version='1.0.0', author='R2R')
    (target / 'r2r_package.yaml').write_text(json.dumps(spec))
    (target / 'native-build.json').write_text(json.dumps(dict(sdk_abi=1, id=name,
        system=platform.system(), architecture=platform.machine())))
    (target / 'primitive.cpp').write_text(source)
    command = ['c++', '-std=c++17', '-shared', '-fPIC', '-pthread', '-O1',
        '-fvisibility=hidden', '-fvisibility-inlines-hidden',
        '-I'+str(ROOT/'cpp_sdk/include'), '-I'+str(BUILD/'sdk/include'),
        '-DR2R_PRIMITIVE_ID="'+name+'"', str(target/'primitive.cpp'),
        '-o', str(target/'lib/primitive.so')]
    cached = Path(_CACHE.name) / (hashlib.sha256((name+source).encode()).hexdigest()+'.so')
    if not cached.exists():
        result = subprocess.run(command, capture_output=True, text=True, timeout=90)
        if result.returncode:
            raise RuntimeError(result.stdout+result.stderr)
        shutil.copyfile(target/'lib/primitive.so', cached)
    else:
        shutil.copyfile(cached, target/'lib/primitive.so')
    return target


class NativeReplicaE2E(_ReplicaE2E):
    # Account for cold Python-host startup after evicting a native bucket.
    parallel_delay = 2.0
    def prepare_primitives(self, primitives, manifest):
        if primitives.parent.name in getattr(self, 'python_nodes', set()):
            return
        serve_only = self._testMethodName == 'test_serve_only_stream_keeps_external_requests_separate'
        if serve_only:
            for stem in ('StreamSource','StreamSink'):
                path = primitives / ('R2R_Test_'+stem+'.py')
                if path.exists():
                    path.write_text(path.read_text().replace('range(56)','range(12)'))
        for short_name in ('Pool', 'Partitioned', 'Mergeable', 'StreamCompute'):
            path = primitives / ('R2R_Test_'+short_name+'.py')
            if not path.exists():
                continue
            name = 'R2R.Test.'+short_name
            capability = next((item for item in manifest['capabilities'] if item['id'] == name), None)
            tree = ast.parse(path.read_text())
            declaration = next(node for node in ast.walk(tree) if isinstance(node, ast.Call)
                               and isinstance(node.func, ast.Attribute) and node.func.attr == 'primitive')
            spec = ast.literal_eval(next(item.value for item in declaration.keywords if item.arg == 'spec'))
            name = 'R2R.Test.'+short_name
            source = STREAM_SOURCE if short_name == 'StreamCompute' else REQUEST_SOURCE
            if short_name == 'StreamCompute' and serve_only:
                spec['scheduling']['min_replicas'] = 2
                spec['scheduling']['idle_timeout_ms'] = 30000
                source = SERVE_STREAM_SOURCE
            compile_package(primitives.parent/'cpp', name, spec, source)
            path.rename(path.with_suffix('.py.source'))
            if capability is not None:
                capability['implementations'][0].update(name='cpp',driver='cpp')


    def test_serve_only_stream_keeps_external_requests_separate(self):
        trace = self.root / 'serve-stream-results.jsonl'
        plan = dict(id='serve_stream', graph_version=2,
            services=dict(compute=dict(primitive='R2R.Test.StreamCompute', scheduling=dict(enabled=True),
                inputs=dict(frames='observations'),outputs=dict(actions='actions'))),
            steps=[dict(step_id='request_'+str(index),service='compute',request={}) for index in range(12)]+
                [dict(step_id='source',action='R2R.Test.StreamSource',outputs=dict(frames='observations')),
                 dict(step_id='sink',action='R2R.Test.StreamSink',params=dict(trace=str(trace)),
                      inputs=dict(actions='actions'))])
        self.call('task_register',dict(plan=plan,expected_revision=self.call('task_list')['revision']))
        session = self.call('task_run',dict(task_id=plan['id'],
            expected_revision=self.call('task_list')['revision']))['session_id']
        outcomes = self.completed(session)
        rows = [json.loads(line) for line in trace.read_text().splitlines()]
        self.assertEqual([row['sample_id'] for row in rows],list(range(12)))
        self.assertEqual(len({row['pid'] for row in rows}),2)
        replies = [outcomes['request_'+str(index)] for index in range(12)]
        self.assertEqual(sorted(reply['sample_id'] for reply in replies),list(range(12)))
        self.assertEqual(len({reply['request_id'] for reply in replies}),12)


# Keep unittest from collecting the imported base class a second time.
del _ReplicaE2E
if __name__ == '__main__':
    unittest.main()
