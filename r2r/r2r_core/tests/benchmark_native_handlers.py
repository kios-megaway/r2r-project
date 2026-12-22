"""Compare ordinary Native execute() through the real pipe against a Git baseline."""
import argparse
import json
import os
from pathlib import Path
import shlex
import shutil
import statistics
import struct
import subprocess
import tempfile
import time

ROOT=Path(__file__).resolve().parents[2]


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build',required=True)
    parser.add_argument('--baseline',default='1d7284c')
    parser.add_argument('--count',type=int,default=5000)
    parser.add_argument('--samples',type=int,default=9)
    parser.add_argument('--cpu',type=int)
    args=parser.parse_args()
    if args.count<1 or args.samples<1:parser.error('count and samples must be positive')
    if args.cpu is not None:os.sched_setaffinity(0,{args.cpu})
    build=Path(args.build).resolve()
    with tempfile.TemporaryDirectory(prefix='r2r-native-benchmark-') as tmp:
        temp=Path(tmp)
        sdk_before=temp/'sdk_before'
        shutil.copytree(ROOT/'cpp_sdk/include',sdk_before)
        tracked=subprocess.check_output(['git','ls-tree','-r','--name-only',args.baseline,'cpp_sdk/include'],cwd=ROOT).decode().splitlines()
        for name in tracked:
            target=sdk_before/Path(name).relative_to('cpp_sdk/include')
            target.parent.mkdir(parents=True,exist_ok=True)
            target.write_bytes(subprocess.check_output(['git','show',args.baseline+':'+name],cwd=ROOT))
        source=temp/'before.cpp'
        source.write_bytes(subprocess.check_output(['git','show',args.baseline+':r2r_core/src/native_worker.cpp'],cwd=ROOT))
        for name in subprocess.check_output(['git','ls-tree','-r','--name-only',args.baseline,'r2r_core/src'],cwd=ROOT).decode().splitlines():
            if Path(name).name.startswith('native_') and name.endswith('.hpp'):
                (temp/Path(name).name).write_bytes(subprocess.check_output(['git','show',args.baseline+':'+name],cwd=ROOT))
        flags={}
        for line in (build/'r2r_core/CMakeFiles/r2r_native_worker.dir/flags.make').read_text().splitlines():
            if ' = ' in line:
                key,value=line.split(' = ',1);flags[key]=shlex.split(value)
        subprocess.run(['c++','-I'+str(sdk_before),*flags['CXX_DEFINES'],*flags['CXX_INCLUDES'],*flags['CXX_FLAGS'],'-c',str(source),'-o',str(temp/'before.o')],check=True)
        link=shlex.split((build/'r2r_core/CMakeFiles/r2r_native_worker.dir/link.txt').read_text())
        link[link.index('CMakeFiles/r2r_native_worker.dir/src/native_worker.cpp.o')]=str(temp/'before.o')
        link[link.index('-o')+1]=str(temp/'before')
        subprocess.run(link,cwd=build/'r2r_core',check=True)
        package=temp/'package';(package/'lib').mkdir(parents=True)
        (package/'r2r_package.yaml').write_text('id: R2R.Bench.Native\nlang: cpp\nversion: "1"\nauthor: bench\nsummary: bench\nargs: []\ninputs: []\noutputs: []\nwaits: []\nemits: []\n')
        (temp/'plugin.cpp').write_text('#include <r2r/primitive.hpp>\nr2r::Json execute(r2r::Context& ctx) {return {{"value",ctx.param<int>("value",1)}};}\nR2R_PRIMITIVE(execute)\n')
        subprocess.run(['c++','-O3','-std=c++17','-shared','-fPIC','-pthread','-DR2R_PRIMITIVE_ID="R2R.Bench.Native"',
                        '-I'+str(ROOT/'cpp_sdk/include'),'-I'+str(build/'sdk/include'),str(temp/'plugin.cpp'),'-ldl','-o',str(package/'lib/primitive.so')],check=True)
        package_before=temp/'package_before'
        shutil.copytree(package,package_before)
        subprocess.run(['c++','-O3','-std=c++17','-shared','-fPIC','-pthread','-DR2R_PRIMITIVE_ID="R2R.Bench.Native"',
                        '-I'+str(sdk_before),'-I'+str(build/'sdk/include'),str(temp/'plugin.cpp'),'-ldl','-o',str(package_before/'lib/primitive.so')],check=True)
        payload=json.dumps(dict(request='execute',primitive_id='R2R.Bench.Native',params_json='{}',session_id='bench',step_id='call')).encode()
        frame=struct.pack('!III',0x52325250,len(payload),0)+payload
        def measure(binary,plugin):
            incoming,writer=os.pipe();reader,outgoing=os.pipe()
            with open(os.devnull,'wb') as log:
                worker=subprocess.Popen([str(binary),'--in-fd',str(incoming),'--out-fd',str(outgoing),'--worker-id','0','--script-dir',str(plugin)],
                    pass_fds=(incoming,outgoing),stdout=log,stderr=log)
                os.close(incoming);os.close(outgoing)
                def exact(size):
                    data=b''
                    while len(data)<size:
                        part=os.read(reader,size-len(data))
                        if not part:raise EOFError('Worker exited')
                        data+=part
                    return data
                def call():
                    os.write(writer,frame)
                    magic,size,count=struct.unpack('!III',exact(12))
                    assert magic==0x52325250 and count==0
                    return exact(size)
                try:
                    assert json.loads(call())['data']==dict(value=1)
                    for _ in range(200):call()
                    samples=[]
                    for _ in range(args.samples):
                        started=time.perf_counter_ns()
                        for _ in range(args.count):call()
                        samples.append((time.perf_counter_ns()-started)/args.count/1000)
                    return samples
                finally:
                    os.close(writer);os.close(reader);worker.wait(timeout=5)
        measurements=dict(before=[],after=[])
        for name,binary in [('before',temp/'before'),('after',build/'bin/r2r_native_worker'),
                            ('after',build/'bin/r2r_native_worker'),('before',temp/'before')]:
            measurements[name].append(measure(binary,package_before if name=='before' else package))
        summary={name:statistics.mean(statistics.median(group) for group in groups) for name,groups in measurements.items()}
        print(json.dumps(dict(baseline=args.baseline,count=args.count,samples=args.samples,cpu=args.cpu,
            measurements_us=measurements,summary_us=summary,change_percent=(summary['after']/summary['before']-1)*100),indent=2))


if __name__=='__main__':main()
