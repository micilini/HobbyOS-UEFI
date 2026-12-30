#!/usr/bin/env python3
"""Actual full-population exporter, sanitizer runs and compiling causal mutants."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess
from numa_verify import require

def run(out):
    out=out.resolve();out.mkdir(parents=True,exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1')
    source=Path('kernel/src/memory/tlb_fixture.c')
    inputs={str(p):hashlib.sha256(p.read_bytes()).hexdigest() for p in
            [source,Path(__file__),Path('scripts/tlb-capacity-host.c'),Path('kernel/src/memory/tlb_proof.c'),
             *sorted(Path('kernel').rglob('*.h'))]}
    records=[]
    flags=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-ffunction-sections',
           '-fdata-sections','-Wl,--gc-sections','-DHOBBYOS_SELFTEST=1','-DHOBBYOS_DEBUG_ASSERT=0',
           '-DHOBBYOS_MAX_CPUS=2048','-I','kernel/src/memory','-fno-pie','-no-pie']
    def call(name,argv,expected=0,marker=None):
        p=subprocess.run(argv,capture_output=True,env=env,timeout=60)
        (out/(name+'.out')).write_bytes(p.stdout);(out/(name+'.err')).write_bytes(p.stderr)
        records.append(dict(name=name,argv=argv,exit=p.returncode,expected=expected,
            stdout=hashlib.sha256(p.stdout).hexdigest(),stderr=hashlib.sha256(p.stderr).hexdigest()))
        (out/'commands.json').write_text(json.dumps(records,indent=2)+'\n')
        require(p.returncode==expected and (marker is None or marker.encode() in p.stderr),'CAPACITY_HOST '+name)
    mutants=[('truncate-32','while (slot<r->target_count && slot<HOBBYOS_MAX_CPUS)','while (slot<r->target_count && slot<32)',
              'seen==g_cpu_count'),
             ('omit-last','while (slot<r->target_count && slot<HOBBYOS_MAX_CPUS)','while (slot+1<r->target_count && slot<HOBBYOS_MAX_CPUS)',
              'seen==g_cpu_count'),
             *[('merge-'+k,f's->{k}!=first->{k}','false','value==s->value') for k in ('value','cr3','loads','success')],
             ('infer-apic','i?",":"",s->slot,s->apic','i?",":"",s->slot,s->slot*3+7','apic==s->apic'),
             ('ignore-full-counts','r->target_count==g_cpu_count && cpu_request_complete(r)',
              'r->target_count==g_cpu_count','!emit_operation(0,0,0,&interval)'),
             ('ignore-population','r->target_count==g_cpu_count && cpu_request_complete(r)',
              'cpu_request_complete(r)','!emit_operation(0,0,0,&interval)')]
    for mode,options in [('normal',[]),('ubsan',['-fsanitize=undefined','-fno-sanitize-recover=all']),
                         ('asan',['-fsanitize=address','-fno-omit-frame-pointer'])]:
        for mutation in [None,*mutants]:
            name=mode+('-'+mutation[0] if mutation else '')
            binary=out/name;extra=[]
            if mutation:
                label,old,new,marker=mutation;text=source.read_text()
                require(text.count(old)==1,'CAPACITY_MUTANT_ANCHOR')
                mutated=out/(name+'.c');mutated.write_text(text.replace(old,new,1))
                extra=[f'-DTLB_CAPACITY_SOURCE="{mutated}"']
            call(name+'-build',flags+options+extra+['scripts/tlb-capacity-host.c','kernel/src/memory/tlb_proof.c','-o',str(binary)])
            for n in ([129] if mutation else [1,33,65,129,2048]):
                call(name+'-'+str(n),[str(binary),str(n)],-6 if mutation else 0,
                     marker if mutation else f'TLB_CAPACITY_HOST PASS cpus={n} negative_counts=6 privileged=SUBSTITUTED')
    require(all(hashlib.sha256(Path(p).read_bytes()).hexdigest()==v for p,v in inputs.items()),'CAPACITY_HOST_CHANGED')
    result=dict(status='PASS',inputs=inputs,positives=15,mutants=len(mutants)*3,sanitizers=['normal','ubsan','asan'],
                count_refusals=90,privileged='SUBSTITUTED',guest_boots=0,commands=records)
    (out/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps({k:v for k,v in result.items() if k not in ('inputs','commands')}))

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',type=Path,required=True)
    run(p.parse_args().output)
