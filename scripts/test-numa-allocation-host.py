#!/usr/bin/env python3
"""C14 actual allocator, real threads, sanitizers and compiling causal faults."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess
import time

CASES='index scale local distance-a distance-b memoryless unreachable pressure constrained oom migration prefix concurrent fallback disabled cached'.split()
MODES={'normal':[], 'ubsan':['-fsanitize=undefined','-fno-sanitize-recover=all'],
       'asan':['-fsanitize=address','-fno-omit-frame-pointer']}
# Each variant changes the implementation, never the checker or its outcome.
MUTANTS=[
 ('global-first','pmem.c',[('if (!remote) return frame_node_locked(local,physical);',
   'if (!remote) return frame_reserve_locked(g_min_alloc_frame,g_alloc_limit_frames,1,1,physical);')],'local','local-first'),
 ('id-order','numa_alloc.c',[('if (before <= distance) break;', 'if (previous <= to) break;')],'distance-a','directed-distance'),
 ('unreachable','numa_alloc.c',[('if (!p.managed[to] || distance == 255u) continue;',
   'if (!p.managed[to]) continue;')],'unreachable','unreachable-refusal'),
 ('memoryless','numa_alloc.c',[('if (!p.managed[to] || distance == 255u) continue;',
   'if (distance == 255u) continue;')],'memoryless','skip-memoryless'),
 ('origin','numa_alloc.h',[('p->ranges[i].node : NUMA_NODE_NONE;', '0u : NUMA_NODE_NONE;')],'local','physical-provenance'),
 ('peer-drain','pmem.c',[('s < HOBBYOS_MAX_CPUS; ++s)\n        for (unsigned i = 0; i < CACHE_WIDTH; i += CACHE_BATCH)',
   's < 1; ++s)\n        for (unsigned i = 0; i < CACHE_WIDTH; i += CACHE_BATCH)')],'pressure','drain-before-remote'),
 ('stale-cpu','pmem.c',[('single ? numa_alloc_cpu(&g_numa_index,slot) : NUMA_NODE_NONE;',
   'single ? numa_alloc_cpu(&g_numa_index,0) : NUMA_NODE_NONE;')],'migration','repin-node'),
 ('node-cached','pmem.c',[('++rows[node].cached;', 'rows[node].cached += 2;')],'cached','node-census'),
 ('node-prefix','pmem.c',[('if (o->nodes && !observation_nodes(o->nodes,start,width,true,allocated))',
   'if (false && o->nodes && !observation_nodes(o->nodes,start,width,true,allocated))')],'prefix','prefix-maintained'),
 ('constrained','pmem.c',[('single ? numa_alloc_cpu(&g_numa_index,slot) : NUMA_NODE_NONE;',
   '(single || pages == 1) ? numa_alloc_cpu(&g_numa_index,slot) : NUMA_NODE_NONE;')],'constrained','constrained-global'),
 ('premature-oom','pmem.c',[('if (node == NUMA_NODE_NONE) break;',
   'if (node == NUMA_NODE_NONE || i) break;')],'oom','no-premature-oom'),
 ('duplicate','pmem.c',[('(void)bitmap_set_range(&g_bitmap, first, pages);',
   '/* Fault: bitmap ownership not published. */')],'local','unique-delivery'),
]

def sha(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()

def run(out):
    out=out.resolve();out.mkdir(parents=True,exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:halt_on_error=1:abort_on_error=1',
             UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    sources=['scripts/numa-allocation-host.c','scripts/per-cpu-allocator-host.c',
             'kernel/src/memory/pmem.c','kernel/src/memory/pmem.h','kernel/src/memory/numa_alloc.c',
             'kernel/src/memory/numa_alloc.h','kernel/src/memory/allocator_cache.h',
             'kernel/src/memory/heap.c','kernel/src/acpi/numa_plan.c','kernel/src/acpi/numa_plan.h',
             'kernel/src/utils/bitmap.c','kernel/src/core/lock_graph.c',str(Path(__file__).resolve())]
    inputs={p:sha(Path(p)) for p in sources}
    (out/'plan.json').write_text(json.dumps(dict(cases=CASES,modes=MODES,mutants=MUTANTS,inputs=inputs,
        sanitizers={k:env[k] for k in ('ASAN_OPTIONS','UBSAN_OPTIONS')}),indent=2)+'\n')
    rows=[]
    def call(folder,name,argv):
        start=time.time_ns()
        r=subprocess.run(argv,env=env,capture_output=True,timeout=90)
        (folder/(name+'.stdout')).write_bytes(r.stdout);(folder/(name+'.stderr')).write_bytes(r.stderr)
        receipt=dict(argv=argv,started=start,ended=time.time_ns(),exit=r.returncode,
                     stdout=hashlib.sha256(r.stdout).hexdigest(),stderr=hashlib.sha256(r.stderr).hexdigest())
        (folder/(name+'.json')).write_text(json.dumps(receipt,indent=2)+'\n')
        return r
    for mode,flags in MODES.items():
        for mutation in [None,*MUTANTS]:
            label=mutation[0] if mutation else 'original';folder=out/mode/label;folder.mkdir(parents=True)
            include=Path('kernel/src');policy=Path('kernel/src/memory/numa_alloc.c')
            if mutation:
                _,file,patches,case,cause=mutation
                include=folder/'src';(include/'memory').mkdir(parents=True)
                for f in ('pmem.c','heap.c','allocator_cache.h','numa_alloc.c','numa_alloc.h'):
                    data=(Path('kernel/src/memory')/f).read_text()
                    if f==file:
                        for before,after in patches:
                            assert data.count(before)==1,(label,data.count(before));data=data.replace(before,after)
                    (include/'memory'/f).write_text(data)
                policy=include/'memory/numa_alloc.c'
            binary=folder/'test'
            argv=['gcc','-std=gnu11','-O2','-g','-pthread','-Wall','-Wextra','-Werror',
                  '-DHOBBYOS_SELFTEST=1','-DHOBBYOS_LOCK_VALIDATOR=1','-ffunction-sections',
                  '-fdata-sections','-Wl,--gc-sections','-no-pie','-I'+str(include),
                  '-iquote','kernel/src/memory','-Ikernel/src',*flags,
                  'scripts/numa-allocation-host.c','kernel/src/utils/bitmap.c',
                  'kernel/src/core/lock_graph.c',str(policy),'kernel/src/acpi/numa_plan.c','-o',str(binary)]
            compiled=call(folder,'compile',argv)
            if compiled.returncode: raise RuntimeError((mode,label,'BUILD',compiled.stderr.decode()[-1200:]))
            for case in [mutation[3]] if mutation else CASES:
                r=call(folder,case,[str(binary),case])
                expected=(41,b'',('REFUSED '+mutation[4]+'\n').encode()) if mutation else \
                         (0,('PASS numa-allocation '+case+'\n').encode(),b'')
                ok=(r.returncode,r.stdout,r.stderr)==expected
                rows.append(dict(mode=mode,variant=label,case=case,binary=sha(binary),exit=r.returncode,status='PASS' if ok else 'FAIL'))
                print(mode,label,case,rows[-1]['status'],flush=True)
                if not ok:
                    (out/'failure.json').write_text(json.dumps(rows[-1],indent=2)+'\n')
                    raise RuntimeError((mode,label,case,r.returncode,r.stdout.decode()[-200:],r.stderr.decode()[-1200:]))
    report=dict(status='PASS',executions=len(rows),cases=rows,inputs=inputs)
    (out/'result.json').write_text(json.dumps(report,indent=2)+'\n')
    return report

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--output',type=Path,required=True)
    print(json.dumps(run(parser.parse_args().output),sort_keys=True))
