#!/usr/bin/env python3
"""C15 real stack preparation/mapping/retirement across two modeled nodes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import per_cpu_evidence as V
from numa_verify import require

def run(out):
    out=out.resolve();out.mkdir(parents=True,exist_ok=False)
    stack=V.module('stack-guard-host');text,receipt=stack.paging_source()
    (out/'stack-paging-extracted.h').write_text(text)
    sources=['scripts/numa-stack-host.c',*[p for p in stack.SUBJECTS['runtime'] if p!='scripts/stack-runtime-host.c']]
    env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1')
    rows=[]
    def call(name,argv):
        r=subprocess.run(argv,env=env,capture_output=True,timeout=120)
        (out/(name+'.stdout')).write_bytes(r.stdout);(out/(name+'.stderr')).write_bytes(r.stderr)
        (out/(name+'.json')).write_text(json.dumps(dict(argv=argv,exit=r.returncode,
            stdout=hashlib.sha256(r.stdout).hexdigest(),stderr=hashlib.sha256(r.stderr).hexdigest()),indent=2)+'\n')
        require(r.returncode==0,'STACK_HOST_'+name+' '+r.stderr.decode()[-1500:]);return r
    for mode,extra in stack.MODES.items():
        binary=out/mode
        call(mode+'-compile',['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-fno-pie','-no-pie',
            '-ffunction-sections','-fdata-sections','-I'+str(out),*extra,*sources,'-Wl,--gc-sections','-o',str(binary)])
        r=call(mode+'-execute',[str(binary)])
        require(r.stdout==b'NUMA_STACK_HOST PASS actual_stack_mapper=1 nodes=2 retirement=2 rollback=1 boundary=HOSTED\n' and not r.stderr,'STACK_HOST_ORACLE')
        rows.append(dict(mode=mode,status='PASS',binary_sha256=hashlib.sha256(binary.read_bytes()).hexdigest()))
    inputs=sources+['scripts/stack-runtime-host.c','kernel/src/memory/kernel_stack.c','kernel/src/memory/kernel_stack.h',
        'kernel/src/memory/stack_domain.h','kernel/src/acpi/numa_plan.h','scripts/test-numa-stack-host.py']
    result=dict(status='PASS',cases=rows,paging_source=receipt,inputs={p:hashlib.sha256(Path(p).read_bytes()).hexdigest() for p in inputs})
    (out/'result.json').write_text(json.dumps(result,indent=2)+'\n');print(json.dumps(result,sort_keys=True))

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',type=Path,required=True);run(p.parse_args().output)
