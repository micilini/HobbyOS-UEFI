#!/usr/bin/env python3
"""Exercise the real release gate, stack transactions and lock retirement."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess
import time
import per_cpu_evidence as helpers
from numa_verify import require
from validation_resources import before_step

ROOT = Path(__file__).resolve().parents[1]
STACK = helpers.module('stack-guard-host')
SUBJECTS = {
    'release': ('kernel/src/core/rcu_test.c', 'scripts/reader-release-host.c',
                'single wide partial edge late clock not-ready last-wake delayed', 'READER_RELEASE PASS'),
    'stack': ('kernel/src/memory/kernel_stack.c', 'scripts/reader-stack-host.c',
              'single wide partial timeout upper-missing short-targets zero no-memory no-leaf', 'READER_STACK PASS'),
    'range': ('kernel/src/core/lock_graph.c', 'scripts/lock-retirement-host.c',
              'boundaries collision dense random', 'LOCK_RETIREMENT PASS'),
}
MUTANTS = {
    'allow-expiry': ('release','*released<trial.deadline','*released<=trial.deadline','last-wake','opened==valid'),
    'ignore-clock': ('release','*released>=run','(*released>=run || *released<run)','clock','opened==valid'),
    'drop-permit': ('release','i<made;++i) (void)sem_signal','i+1<made;++i) (void)sem_signal','wide','posted==made'),
    'ignore-population': ('release','made==g_cpu_count && LOAD(trial.ready)','made>0 && LOAD(trial.ready)',
                          'partial','opened==valid'),
    'ignore-upper': ('stack','!result.target_count || !cpu_request_complete(&result)) {\n        for',
                     '!result.target_count || result.missing) {\n        for','upper-missing','uncertain batch accepted'),
    'short-set': ('stack','result.target_count!=g_cpu_count ||','false ||','short-targets','uncertain batch accepted'),
    'drop-quarantine': ('stack','i<count;++i) quarantine_new_stack','i+1<count;++i) quarantine_new_stack',
                        'timeout','v.state==STACK_QUARANTINED'),
    'short-range': ('stack','kernel_mapping_invalidate(first,end-first)','kernel_mapping_invalidate(first,end-first-1)',
                     'wide','bytes==high-low'),
    'stale-owner': ('stack','v.generation!=h.generation ||\n        v.state!=STACK_ALLOCATED || v.kind!=STACK_KIND_TASK || !paging_stack_validate(h)',
                    'v.state!=STACK_ALLOCATED || v.kind!=STACK_KIND_TASK','wide','!kernel_stack_test_batch_take(&batch,&h,&p) && !batch.next'),
    'leak-unused': ('stack','while (batch->next<batch->count)','while (batch->next+1<batch->count)',
                    'partial','freed_pages==4*(g_cpu_count-used)'),
    'ignore-last': ('range','group <= (end - 1) >> 3','group < (end - 1) >> 3',
                    'boundaries','!memcmp(expected,graph.instances'),
    'stop-on-retired': ('range','if (!key) break;', 'if (!key || g->instances[(hash + n) % LOCK_GRAPH_INSTANCES].retired) break;',
                        'collision','lock_graph_retire_range(&graph,start,length)==want'),
    'incomplete-probe': ('range','if (!budget) return false;', 'if (!budget) return true;',
                         'dense','!range_has_no_instances'),
}
FLAGS = ['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-Wno-unused-function',
         '-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-fno-pie','-no-pie','-pthread',
         '-DHOBBYOS_SELFTEST=1','-DHOBBYOS_DEBUG_ASSERT=0','-DHOBBYOS_MAX_CPUS=2048']
ENV = dict(ASAN_OPTIONS='detect_leaks=1:halt_on_error=1:abort_on_error=1',
           UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
SOURCES = STACK.SUBJECTS['runtime'][1:]

def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def write(path,value):
    path.write_text(json.dumps(value,indent=2)+'\n')

def inputs():
    files = ['scripts/test-reader-preparation-host.py','scripts/stack-runtime-host.c',
             'scripts/stack-guard-host.py','kernel/src/memory/paging.c', *SOURCES]
    for subject,fixture,_,_ in SUBJECTS.values():
        files.extend((subject,fixture))
    files.extend(str(p.relative_to(ROOT)) for p in sorted((ROOT/'kernel').rglob('*.h')))
    return {s:sha(ROOT/s) for s in sorted(set(files))}

def population(root,origin):
    for mode,extra in STACK.MODES.items():
        for name,(subject,fixture,cases,marker) in SUBJECTS.items():
            for variant in [None]+[k for k,v in MUTANTS.items() if v[0]==name]:
                label=mode+'-'+(variant or name)
                binary=origin/label
                src=root/subject
                text=None
                if variant:
                    _,old,new,case,oracle=MUTANTS[variant]
                    text=(ROOT/subject).read_text()
                    require(text.count(old)==1,'READER_MUTANT_ANCHOR '+variant)
                    text=text.replace(old,new)
                    src=origin/(label+'.c')
                build=[*FLAGS,*extra,'-iquote',str((root/subject).parent),'-I'+str(origin),
                       '-DSUBJECT="'+str(src)+'"',fixture,*(SOURCES if name=='stack' else []),
                       '-o',str(binary)]
                yield label+'-build',build,0,None,text
                for arg in ([case] if variant else cases.split()):
                    yield label+'-'+arg,[str(binary),arg],-6 if variant else 0,oracle if variant else marker,None

def verify(out):
    plan=json.loads((out/'plan.json').read_text())
    require(plan['inputs']==inputs() and plan['sanitizers']==ENV,'READER_INPUTS')
    paging,info=STACK.paging_source()
    require((out/'stack-paging-extracted.h').read_text()==paging and plan['paging']==info,'READER_PAGING')
    rows=json.loads((out/'commands.json').read_text())
    expected=list(population(Path(plan['root']),Path(plan['out'])))
    require(len(rows)==len(expected),'READER_POPULATION')
    binaries={};positive=negative=0
    for row,(name,argv,code,oracle,text) in zip(rows,expected):
        require(row['name']==name and row['argv']==argv and row['exit']==code and row['started']<row['ended'],
                'READER_COMMAND '+name)
        stdout,stderr=(out/(name+'.'+ext) for ext in ('out','err'))
        require(sha(stdout)==row['stdout'] and sha(stderr)==row['stderr'],'READER_RAW')
        if oracle is None:
            label=name.removesuffix('-build')
            binaries[label]=sha(out/label)
            require(not stdout.read_bytes() and not stderr.read_bytes(),'READER_COMPILER')
            if text: require((out/(label+'.c')).read_text()==text,'READER_MUTANT_SOURCE')
        elif code:
            require(oracle in stderr.read_text(),'READER_MUTANT_CAUSE '+name)
            negative+=1
        else:
            require(stdout.read_text()==oracle+'\n' and not stderr.read_bytes(),'READER_POSITIVE '+name)
            positive+=1
    result=json.loads((out/'result.json').read_text())
    require(result==dict(status='PASS',binaries=binaries,positives=positive,mutants=negative,
            guest_boots=0,privileged_delivery='SUBSTITUTED'),'READER_RESULT')
    return {k:v for k,v in result.items() if k!='binaries'}

def run(out):
    out.mkdir(parents=True,exist_ok=False)
    before_step(out,'fixtures')
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    paging,info=STACK.paging_source()
    (out/'stack-paging-extracted.h').write_text(paging)
    write(out/'plan.json',dict(inputs=inputs(),sanitizers=ENV,root=str(ROOT),out=str(out),paging=info))
    rows=[];binaries={};positive=negative=0
    for name,argv,code,oracle,text in population(ROOT,out):
        label=name.removesuffix('-build')
        if text:(out/(label+'.c')).write_text(text)
        started=time.time_ns()
        result=subprocess.run(argv,cwd=ROOT,capture_output=True,timeout=120,env=dict(os.environ,**ENV))
        stdout,stderr=(out/(name+'.'+ext) for ext in ('out','err'))
        stdout.write_bytes(result.stdout);stderr.write_bytes(result.stderr)
        rows.append(dict(name=name,argv=argv,exit=result.returncode,started=started,ended=time.time_ns(),
                         stdout=sha(stdout),stderr=sha(stderr)))
        write(out/'commands.json',rows)
        require(result.returncode==code,'READER_EXIT '+name+' '+result.stderr.decode(errors='replace')[-1400:])
        if not oracle:binaries[label]=sha(out/label)
        elif code:
            require(oracle in stderr.read_text(),'READER_CAUSE '+name+' '+stderr.read_text()[-600:])
            negative+=1
        else:
            require(stdout.read_text()==oracle+'\n' and not stderr.read_bytes(),'READER_OUTPUT '+name)
            positive+=1
        print(name,'PASS',flush=True)
    write(out/'result.json',dict(status='PASS',binaries=binaries,positives=positive,mutants=negative,
                                 guest_boots=0,privileged_delivery='SUBSTITUTED'))
    return verify(out)

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--verify',action='store_true')
    a=parser.parse_args()
    print(json.dumps((verify if a.verify else run)(a.output.resolve()),sort_keys=True))
