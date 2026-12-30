#!/usr/bin/env python3
"""Semantic refusals recompute CRC/FNV; transport refusals keep corrupt bytes."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import zlib
from numa_scheduler_verify import scheduling,decode
from numa_verify import require,FNV_INIT,MASK64

def run(capture,out):
    out.mkdir(parents=True,exist_ok=False)
    original=(capture/'qemu-serial.log').read_bytes();meta=json.loads((capture/'launch.json').read_text());profile=meta['profile']
    commands=[json.loads(x) for x in (capture/'commands.jsonl').read_text().splitlines()]
    command=next(r for r in commands if r['payload']=='cpu topology')
    cpuid=original[command['start_byte_count']:command['end_byte_count']]
    raw=b'\n'.join(x for x in original.splitlines() if not x.startswith(b'[CPU_TOPOLOGY]'))+b'\n'+b'\n'.join(
        x for x in cpuid.splitlines() if x.startswith(b'[CPU_TOPOLOGY]'))+b'\n'
    positive=scheduling(raw,profile);rows=decode(raw)
    prefix=b'\n'.join(x for x in raw.splitlines() if not x.startswith(b'[NUMA_SCHED]'))+b'\n'
    def encode(items):
        result=[];digest=FNV_INIT
        for seq,(tag,value) in enumerate(items):
            row=dict(value,seq=seq)
            if tag=='END':row.update(records=seq,hash=digest)
            body=('[NUMA_SCHED]['+tag+'] '+' '.join(k+'='+str(v) for k,v in row.items())).encode()
            result.append(body+f' crc={zlib.crc32(body):08x}\n'.encode())
            for byte in body+b'\n':digest=((digest^byte)*1099511628211)&MASK64
        return prefix+b'\n'+b''.join(result)
    cases=[]
    def row(items,trial):return next(v for tag,v in items if tag=='TRIAL' and v['trial']==trial)
    def reject(name,edit,cause):
        items=copy.deepcopy(rows);edit(items);bad=encode(items)
        try:scheduling(bad,profile)
        except ValueError as exc:require(str(exc)==cause,name+': '+str(exc))
        else:raise ValueError('accepted '+name)
        cases.append(dict(name=name,status='PASS',refusal=cause,sha256=hashlib.sha256(bad).hexdigest()))
    reject('missing-trial',lambda x:x.pop(1),'SCHED_POPULATION')
    reject('zero-lifetime',lambda x:row(x,0).update(life=0),'SCHED_LIFETIME')
    reject('stale-hint',lambda x:row(x,1).update(hint_life=0),'SCHED_HINT_GENERATION')
    reject('forged-node',lambda x:row(x,1).update(node=row(x,0)['requested']),'SCHED_HINT_GENERATION')
    reject('reserved-backing',lambda x:row(x,0).update(physical=0),'SCHED_PHYSICAL_ORIGIN')
    reject('short-stack',lambda x:row(x,0).update(bytes=4096),'SCHED_STACK_RANGE')
    reject('wrong-cpu',lambda x:row(x,1).update(slot=row(x,0)['slot']),'SCHED_DESTINATION')
    reject('wrong-apic',lambda x:row(x,1).update(apic=99999),'SCHED_PHYSICAL_EXECUTION')
    reject('wrong-first',lambda x:row(x,5).update(first=1),'SCHED_PHYSICAL_EXECUTION')
    reject('forbidden-affinity',lambda x:row(x,4).update(mask=1),'SCHED_TRIAL_PROFILE')
    reject('disabled-not-used',lambda x:row(x,2).update(disabled=0),'SCHED_TRIAL_PROFILE')
    reject('creation-redirect',lambda x:row(x,1).update(initial=0),'SCHED_INITIAL_PUBLICATION')
    reject('lost-wake',lambda x:row(x,5).update(delivered=0),'SCHED_EXACT_DELIVERY')
    reject('wrong-publication',lambda x:row(x,6).update(published=row(x,5)['published']),'SCHED_EXACT_DELIVERY')
    reject('wrong-cell',lambda x:row(x,5).update(consumed=row(x,5)['cell']+1),'SCHED_EXACT_DELIVERY')
    reject('stale-run',lambda x:row(x,3).update(run=1),'SCHED_RUN')
    reject('incomplete-retirement',lambda x:x[-1][1].update(reaped=0),'SCHED_COMPLETION')
    reject('unproved-reap',lambda x:x[2][1].update(complete=0),'SCHED_RETIREMENT')
    bad=raw.replace(b'[NUMA_SCHED][TRIAL]',b'[NUMA_SCHED][TRIAX]',1)
    try:scheduling(bad,profile)
    except ValueError as exc:require(str(exc)=='SCHED_CRC','RAW_CRC_CONTROL')
    else:raise ValueError('accepted corrupt CRC')
    cases.append(dict(name='raw-crc',status='PASS',refusal='SCHED_CRC',sha256=hashlib.sha256(bad).hexdigest()))
    bad=raw[:raw.index(b'[NUMA_SCHED][END]')]
    try:scheduling(bad,profile)
    except ValueError as exc:require(str(exc)=='SCHED_ENVELOPE','TRUNCATION_CONTROL')
    else:raise ValueError('accepted truncation')
    cases.append(dict(name='truncation',status='PASS',refusal='SCHED_ENVELOPE',sha256=hashlib.sha256(bad).hexdigest()))
    result=dict(status='PASS',positive=positive,negative_controls=cases,serial_sha256=hashlib.sha256(original).hexdigest(),profile=profile)
    (out/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(dict(status='PASS',negative_controls=len(cases),profile=profile)))
    return result

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--capture',type=Path,required=True);p.add_argument('--output',type=Path,required=True)
    a=p.parse_args();run(a.capture,a.output)
