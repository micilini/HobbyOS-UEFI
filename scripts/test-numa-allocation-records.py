#!/usr/bin/env python3
"""Reject semantic corruption even after recomputing the transport CRC/FNV."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import re
import zlib
from numa_allocation_verify import allocation,decode
from numa_verify import require,inventory,FNV_INIT,MASK64,verify

def run(capture,out):
    out.mkdir(parents=True,exist_ok=False)
    raw=(capture/'qemu-serial.log').read_bytes();profile=json.loads((capture/'launch.json').read_text())['profile']
    verify(raw,profile);positive=allocation(raw,profile);rows=decode(raw)
    base=[line for line in raw.splitlines(keepends=True) if not(line.startswith(b'[NUMA_ALLOC]') and b'[SUMMARY]' not in line)]
    def encode(items):
        result=[];digest=FNV_INIT
        for seq,(tag,fields) in enumerate(items):
            row=dict(fields,seq=seq)
            if tag=='END':row.update(records=seq,hash=digest)
            body=('[NUMA_ALLOC]['+tag+'] '+' '.join(k+'='+str(v) for k,v in row.items())).encode()
            result.append(body+f' crc={zlib.crc32(body):08x}\n'.encode())
            for byte in body+b'\n':digest=((digest^byte)*1099511628211)&MASK64
        return b''.join(base)+b'\n'+b''.join(result)
    cases=[]
    def reject(name,edit,expected):
        bad=copy.deepcopy(rows);edit(bad);encoded=encode(bad)
        try:allocation(encoded,profile)
        except ValueError as exc:
            require(str(exc)==expected,name+': unexpected refusal '+str(exc))
            cases.append(dict(name=name,status='PASS',refusal=str(exc),mutated_sha256=hashlib.sha256(encoded).hexdigest()))
        else:raise ValueError('accepted mutant '+name)
    def row(items,tag,**where):return next(v for k,v in items if k==tag and all(v.get(a)==b for a,b in where.items()))
    local=row(rows,'BEGIN')['local']
    def local_free(items):
        cell=row(items,'NODE',stage=1,node=local);cut=row(items,'CUT',stage=1)
        cell['global']+=1;cell['clients']-=1;cut['global']+=1;cut['clients']-=1
    reject('release-count',lambda x:row(x,'END').update(released=0),'ALLOC_COMPLETION')
    reject('local-still-free',local_free,'ALLOC_EXHAUSTED_LOCAL')
    reject('node-cached',lambda x:row(x,'NODE',stage=0,node=0).update(
        cached=row(x,'NODE',stage=0,node=0)['cached']+1,clients=row(x,'NODE',stage=0,node=0)['clients']-1),'ALLOC_GLOBAL_CENSUS')
    reject('missing-node',lambda x:x.remove(next(pair for pair in x if pair[0]=='NODE')),'ALLOC_NODE_POPULATION')
    owned=[r for tag,r in rows if tag=='OWNED'];require(len(owned)>1,'CONTROL_GEOMETRY')
    reject('duplicate-address',lambda x:row(x,'OWNED',index=owned[1]['index']).update(first=owned[0]['first']),'ALLOC_DUPLICATE_PAGE')
    reject('wrong-origin',lambda x:row(x,'OWNED').update(node=positive['remote']),'ALLOC_ADDRESS_PROVENANCE')
    reserved=next(r for tag,r in inventory(raw) if tag=='LIMITS')['image_first']
    reject('reserved-address',lambda x:row(x,'OWNED').update(first=reserved),'ALLOC_ADDRESS_PROVENANCE')
    reject('local-recovery',lambda x:row(x,'RECOVERY').update(recovered=0),'ALLOC_RECOVERY')
    reject('data-count',lambda x:row(x,'RECOVERY').update(checked_words=1),'ALLOC_RECOVERY')
    reject('cpu-witness',lambda x:row(x,'WORKER',role=1).update(apic=99999),'ALLOC_EXECUTION')
    reject('lifetime',lambda x:row(x,'WORKER',role=1).update(life=0),'ALLOC_EXECUTION')
    reject('bounded-oom',lambda x:row(x,'BOUND').update(returned=1),'ALLOC_BOUND_OOM')
    reject('dma-limit',lambda x:row(x,'DMA').update(limit=4096),'ALLOC_DMA_LIMIT')
    reject('stale-run',lambda x:row(x,'RECOVERY').update(run=1),'ALLOC_RUN')
    if profile in ('c14-four','c14-inverted','c16-four-slit','c16-four-inverted'):
        other=3;span=next(r for tag,r in inventory(raw) if tag=='RANGE' and r['node']==other)
        def distant(items):
            row(items,'END').update(remote=other)
            row(items,'OWNED',index=owned[-1]['index']).update(first=span['first'],node=other)
        reject('farther-choice',distant,'ALLOC_ORDERED_FALLBACK')
    damaged=raw.replace(b'[NUMA_ALLOC][RECOVERY]',b'[NUMA_ALLOC][RECOVERX]',1)
    try:allocation(damaged,profile)
    except ValueError as exc:require(str(exc)=='ALLOC_CRC','CRC_CONTROL')
    else:raise ValueError('CRC corruption accepted')
    cases.append(dict(name='raw-crc',status='PASS',refusal='ALLOC_CRC',mutated_sha256=hashlib.sha256(damaged).hexdigest()))
    report=dict(status='PASS',positive=positive,negative_controls=cases,
                serial_sha256=hashlib.sha256(raw).hexdigest(),profile=profile)
    (out/'result.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(dict(status='PASS',negative_controls=len(cases),profile=profile)))
    return report

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--capture',type=Path,required=True);p.add_argument('--output',type=Path,required=True)
    a=p.parse_args();run(a.capture,a.output)
