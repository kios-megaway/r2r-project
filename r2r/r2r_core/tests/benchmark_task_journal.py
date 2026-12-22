from pathlib import Path
import subprocess,tempfile,os
import argparse
parser=argparse.ArgumentParser(description='Compare ordinary-mode journal append with a Git baseline.')
parser.add_argument('--baseline',default='946556d7c28d073faedb08027276d7c930a3e4c4')
parser.add_argument('--samples',type=int,default=7)
parser.add_argument('--scale',type=int,default=1,help='multiply each event count to reduce short-run noise')
parser.add_argument('--cpu',type=int,help='pin benchmark binaries to the same allowed CPU')
args=parser.parse_args()
if args.samples<1 or args.scale<1:parser.error('samples and scale must be positive')
if args.cpu is not None and args.cpu not in os.sched_getaffinity(0):parser.error('CPU is outside the allowed affinity')
root=Path(__file__).resolve().parents[2]
temp=Path(tempfile.mkdtemp(prefix='r2r-debug-perf-'))
program=r'''#include "r2r/collab/task_journal.hpp"
#include <chrono>
#include <iostream>
#include <filesystem>
int main(int argc,char** argv){
 r2r::collab::TaskJournal journal;
 if(argc>1)journal.set_log_dir(argv[1]);
 r2r::collab::TaskEvent e;e.session_id="bench";e.status="RUNNING";e.action="mock";
 const int n=(argc>1?2000:100000)*R2R_BENCH_SCALE;
 const auto start=std::chrono::steady_clock::now();
 for(int i=0;i<n;++i){e.step_id="step_"+std::to_string(i%1000);e.timestamp_us=i;journal.append(e);}
 std::cout<<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()<<std::endl;
}
'''
(temp/'bench.cpp').write_text(program)
files=['r2r_core/include/r2r/collab/task_journal.hpp','r2r_core/include/r2r/collab/task_event.hpp','r2r_core/src/collab/task_journal.cpp','r2r_core/src/collab/task_event.cpp']
for file in files:
 path=temp/'baseline'/file;path.parent.mkdir(parents=True,exist_ok=True)
 path.write_bytes(subprocess.check_output(['git','show',args.baseline+':'+file],cwd=root))
for version,source in [('baseline',temp/'baseline'),('current',root)]:
 cmd=['g++','-DR2R_BENCH_SCALE='+str(args.scale),'-O3','-DNDEBUG','-std=c++17','-I'+str(source/'r2r_core/include'),'-I'+str(root/'r2r_core/include'),str(temp/'bench.cpp'),str(source/'r2r_core/src/collab/task_journal.cpp'),str(source/'r2r_core/src/collab/task_event.cpp'),'-o',str(temp/version)+'-bench','-lfmt','-lspdlog','-lcrypto','-pthread']
 subprocess.run(cmd,check=True)
print(temp,flush=True)
import statistics,json
results={}
for mode in ['memory','disk']:
 values={version:[] for version in ['baseline','current']}
 for trial in range(args.samples):
  # Alternate execution order so drift/cache pressure cannot always favor one build.
  for version in (['baseline','current'] if trial%2==0 else ['current','baseline']):
   command=[str(temp/version)+'-bench']
   if mode=='disk':command+=[str(temp/(version+'-disk-'+str(trial)))]
   if args.cpu is not None:command=['taskset','-c',str(args.cpu),*command]
   output=subprocess.check_output(command,text=True);values[version].append(float(output.splitlines()[-1]))
 results[mode]={version:{'median_ms':statistics.median(times),'samples_ms':times} for version,times in values.items()}
results['configuration']={'samples':args.samples,'scale':args.scale,'cpu':args.cpu,
 'memory_events':100000*args.scale,'disk_events':2000*args.scale,'order':'alternating'}
print(json.dumps(results,indent=2))
(temp/'results.json').write_text(json.dumps(results,indent=2))
