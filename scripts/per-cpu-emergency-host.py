#!/usr/bin/env python3
"""Execute the actual panic target selector with ICR delivery substituted."""
import argparse
import json
import os
from pathlib import Path
import resource
import subprocess
import tempfile
import memory_evidence as E
import tlb_current as T

SOURCE='kernel/src/apic/lapic.c'
TEST='scripts/tests/lapic_panic_targets_test.c'
MUTATIONS=[
    ('firmware-target','__atomic_load_n(&cpu->state, __ATOMIC_ACQUIRE) != CPU_STATE_ONLINE ||','false ||','!sent_count'),
    ('self-target','cpu->apic_id == self','false','!sent_count'),
    ('wrong-slot','cpu->slot != slot || ','','sent_count==2 && sent[0]==301 && sent[1]==49'),
    ('unknown-identity',' || !cpu_local_arch_id(&self)',' || (cpu_local_arch_id(&self), false)','!sent_count'),
    ('wrong-apic','lapic_write_icr(cpu->apic_id, 0,','lapic_write_icr(slot, 0,','sent_count==3 && sent[0]==301 && sent[1]==49 && sent[2]==3'),
]


def run(output):
    output=Path(output);output.mkdir(parents=True,exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    body=T.functions((E.ROOT/SOURCE).read_text())['lapic_send_broadcast_halt']
    prefix='''#include "apic/lapic.h"
#include "smp/smp_topology.h"
#include "smp/smp_boot.h"
#include "cpu/cpu.h"
extern void lapic_write_icr(uint32_t,uint32_t,uint32_t);
'''
    (output/'actual-function.c').write_text(prefix+body+'\n')
    records=[]
    def command(name,argv,expected=None):
        result=subprocess.run(argv,cwd=E.ROOT,capture_output=True,text=True,timeout=90,
            env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1'))
        log=output/(name+'.log');log.write_text(result.stdout+result.stderr)
        records.append({'argv':list(map(str,argv)),'exit':result.returncode,'log':log.name,
                        'sha256':E.sha(log),'expected':expected})
        E.write(output/(name+'.json'),records[-1])
        E.require((result.returncode==-6 and expected in result.stderr) if expected else result.returncode==0,
                  'EMERGENCY_HOST_UNRELATED_FAILURE: '+name)
    base=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror',
          '-fno-pie','-no-pie','-I'+str(E.ROOT/'kernel/src')]
    with tempfile.TemporaryDirectory(prefix='hobbyos-panic-targets-') as temporary:
        root=Path(temporary);source=root/'actual.c';binary=root/'targets'
        for mode,flags in [('normal',[]),('ubsan',['-fsanitize=undefined']),('asan',['-fsanitize=address'])]:
            source.write_text(prefix+body+'\n')
            command(mode+'-compile',base+flags+[str(source),TEST,'-o',str(binary)])
            command(mode+'-execute',[str(binary)])
        for name,old,new,expected in MUTATIONS:
            E.require(body.count(old)==1,'EMERGENCY_HOST_MUTATION_DRIFT: '+name)
            source.write_text(prefix+body.replace(old,new)+'\n')
            command(name+'-compile',base+[str(source),TEST,'-o',str(binary)])
            command(name+'-execute',[str(binary)],expected)
    result={'status':'PASS','executions':3,'negative_executions':len(MUTATIONS),
        'source_sha256':E.sha(E.ROOT/SOURCE),'test_sha256':E.sha(E.ROOT/TEST),
        'producer_sha256':E.sha(Path(__file__)),'function_sha256':E.sha(output/'actual-function.c'),
        'commands':records,'authority':'Real C target selection; hardware ID and ICR delivery substituted. No VM credit.'}
    E.write(output/'result.json',result);return result


def verify(output):
    output=Path(output);result=json.loads((output/'result.json').read_text())
    E.require(result['status']=='PASS' and result['executions']==3 and
        result['negative_executions']==len(MUTATIONS),'EMERGENCY_HOST_POPULATION')
    E.require(result['source_sha256']==E.sha(E.ROOT/SOURCE) and
        result['test_sha256']==E.sha(E.ROOT/TEST) and result['producer_sha256']==E.sha(Path(__file__)) and
        result['function_sha256']==E.sha(output/'actual-function.c'),'EMERGENCY_HOST_IDENTITY')
    E.require(len(result['commands'])==2*(3+len(MUTATIONS)),'EMERGENCY_HOST_COMMAND_COUNT')
    for row in result['commands']:
        log=output/row['log'];expected=row['expected']
        E.require(E.sha(log)==row['sha256'] and row['exit']==(-6 if expected else 0) and
                  (not expected or expected in log.read_text()),'EMERGENCY_HOST_RAW_RESULT')
    return result


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--evidence',type=Path,required=True)
    p.add_argument('--verify',action='store_true');a=p.parse_args()
    r=verify(a.evidence) if a.verify else run(a.evidence)
    print(json.dumps({k:r[k] for k in ('status','executions','negative_executions')}))
